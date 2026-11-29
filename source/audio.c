/**
 * @file audio.c
 * @brief OpenAL, AudioQueue, AudioFile and ExtAudioFile for the game's SoundEngine, on top of sceAudioOut.
 * @details
 *  - CAF files are parsed here (desc / kuki / pakt / data chunks).
 *  - IMA4 (sound effects, voices, menu music) is decoded in software; AAC-LC (race music) by the Vita's
 *    hardware decoder (sceAudiodec, raw access units, no ADTS).
 *  - A mixer thread renders 48 kHz stereo: every playing OpenAL source plus every running AudioQueue.
 *  - AudioQueue: buffers are decoded when the game enqueues them; once the mixer has played a buffer it is
 *    handed back to the game's output callback from the main run loop (audio_poll), like iOS does when the
 *    queue was created with CFRunLoopGetCurrent().
 */
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/audiodec.h>
#include <psp2/audioout.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/cpu.h>
#include <psp2/sysmodule.h>

#include "cpu.h"
#include "imports.h"
#include "log.h"
#include "macho.h"
#include "objc_rt.h"

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
#define OUT_RATE 48000
#define AQ_ERR_INVALID -66687 // kAudioQueueErr_InvalidQueueType-style error: NULL / unknown queue
#define AF_ERR_INVALID -38   // kAudioFileNotOpenError
#define GRAIN 512

static pthread_mutex_t mix_lock = PTHREAD_MUTEX_INITIALIZER;
static void mixer_start(void);

// ================================================================ CAF reader

typedef struct {
    double mSampleRate;
    uint32_t mFormatID, mFormatFlags, mBytesPerPacket, mFramesPerPacket, mBytesPerFrame, mChannelsPerFrame,
        mBitsPerChannel, mReserved;
} asbd;

typedef struct {
    char path[256];
    asbd fmt;
    uint8_t *data; // audio data (after the 4-byte edit count)
    uint32_t data_size;
    uint8_t *cookie;
    uint32_t cookie_size;
    uint32_t npackets, max_packet;
    uint32_t *pkt_off, *pkt_size; // per packet (variable-size formats)
    int64_t valid_frames;
    int32_t priming, remainder;
} caf_file;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
static double bedbl(const uint8_t *p) {
    uint64_t v = be64(p);
    double d;
    memcpy(&d, &v, 8);
    return d;
}

static void caf_free(caf_file *c) {
    if (!c)
        return;
    free(c->data);
    free(c->cookie);
    free(c->pkt_off);
    free(c->pkt_size);
    free(c);
}

static caf_file *caf_parse(uint8_t *d, long len, const char *path);
static caf_file *caf_open(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        l_warn("CAF: can't open %s", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(len);
    if (!d || fread(d, 1, len, f) != (size_t)len) {
        fclose(f);
        free(d);
        return NULL;
    }
    fclose(f);
    return caf_parse(d, len, path);
}

// Parses a CAF / WAV image in memory (takes ownership of d).
static caf_file *caf_parse(uint8_t *d, long len, const char *path) {
    if (len >= 12 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WAVE", 4)) {
        // RIFF WAVE with 16-bit PCM: presented as a little-endian LPCM CAF
        caf_file *c = calloc(1, sizeof(caf_file));
        strncpy(c->path, path, sizeof(c->path) - 1);
        int ok_fmt = 0;
        for (long off = 12; off + 8 <= len;) {
            const uint8_t *h = d + off;
            uint32_t sz = h[4] | h[5] << 8 | h[6] << 16 | (uint32_t)h[7] << 24;
            if (off + 8 + (int64_t)sz > len)
                sz = len - off - 8;
            const uint8_t *b = h + 8;
            if (!memcmp(h, "fmt ", 4) && sz >= 16) {
                int tag = b[0] | b[1] << 8, ch = b[2] | b[3] << 8, bits = b[14] | b[15] << 8;
                uint32_t rate = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;
                if (tag == 1 && bits == 16 && ch >= 1 && ch <= 2) {
                    c->fmt.mSampleRate = rate;
                    c->fmt.mFormatID = FOURCC('l', 'p', 'c', 'm');
                    c->fmt.mFormatFlags = 4 | 8 | 2; // signed integer, packed, little endian
                    c->fmt.mBytesPerPacket = c->fmt.mBytesPerFrame = 2 * ch;
                    c->fmt.mFramesPerPacket = 1;
                    c->fmt.mChannelsPerFrame = ch;
                    c->fmt.mBitsPerChannel = 16;
                    ok_fmt = 1;
                }
            } else if (!memcmp(h, "data", 4)) {
                c->data_size = sz;
                c->data = malloc(sz ? sz : 1);
                memcpy(c->data, b, sz);
            }
            off += 8 + sz + (sz & 1);
        }
        free(d);
        if (!ok_fmt || !c->data) {
            l_warn("WAV: %s: unsupported format (16-bit PCM only)", path);
            caf_free(c);
            return NULL;
        }
        c->npackets = c->data_size / c->fmt.mBytesPerPacket;
        c->max_packet = c->fmt.mBytesPerPacket;
        c->valid_frames = c->npackets;
        return c;
    }
    if (len < 8 || memcmp(d, "caff", 4)) {
        l_warn("CAF: %s is not a CAF file", path);
        free(d);
        return NULL;
    }
    caf_file *c = calloc(1, sizeof(caf_file));
    strncpy(c->path, path, sizeof(c->path) - 1);
    const uint8_t *pakt = NULL;
    uint32_t pakt_size = 0;
    long off = 8;
    while (off + 12 <= len) {
        const uint8_t *h = d + off;
        int64_t sz = (int64_t)be64(h + 4);
        const uint8_t *body = h + 12;
        if (sz < 0 || off + 12 + sz > len)
            sz = len - off - 12;
        if (!memcmp(h, "desc", 4) && sz >= 32) {
            c->fmt.mSampleRate = bedbl(body);
            c->fmt.mFormatID = be32(body + 8);
            c->fmt.mFormatFlags = be32(body + 12);
            c->fmt.mBytesPerPacket = be32(body + 16);
            c->fmt.mFramesPerPacket = be32(body + 20);
            c->fmt.mChannelsPerFrame = be32(body + 24);
            c->fmt.mBitsPerChannel = be32(body + 28);
            if (c->fmt.mFormatID == FOURCC('l', 'p', 'c', 'm'))
                c->fmt.mBytesPerFrame = c->fmt.mBytesPerPacket;
        } else if (!memcmp(h, "kuki", 4)) {
            c->cookie = malloc(sz);
            memcpy(c->cookie, body, sz);
            c->cookie_size = sz;
        } else if (!memcmp(h, "pakt", 4) && sz >= 24) {
            pakt = body;
            pakt_size = sz;
        } else if (!memcmp(h, "data", 4) && sz >= 4) {
            c->data_size = sz - 4;
            c->data = malloc(c->data_size ? c->data_size : 1);
            memcpy(c->data, body + 4, c->data_size);
        }
        off += 12 + sz;
    }
    if (!c->data) {
        free(d);
        caf_free(c);
        return NULL;
    }
    uint32_t bpp = c->fmt.mBytesPerPacket, fpp = c->fmt.mFramesPerPacket ? c->fmt.mFramesPerPacket : 1;
    if (bpp) {
        c->npackets = c->data_size / bpp;
        c->max_packet = bpp;
        c->valid_frames = (int64_t)c->npackets * fpp;
    }
    if (pakt) {
        uint64_t np = be64(pakt);
        c->valid_frames = (int64_t)be64(pakt + 8);
        c->priming = (int32_t)be32(pakt + 16);
        c->remainder = (int32_t)be32(pakt + 20);
        if (!bpp) { // variable packet sizes: BER-encoded table
            c->npackets = (uint32_t)np;
            c->pkt_off = malloc(np * 4 + 4);
            c->pkt_size = malloc(np * 4 + 4);
            const uint8_t *p = pakt + 24, *end = pakt + pakt_size;
            uint32_t pos = 0;
            for (uint32_t i = 0; i < np; i++) {
                uint32_t v = 0;
                while (p < end) {
                    uint8_t b = *p++;
                    v = v << 7 | (b & 0x7F);
                    if (!(b & 0x80))
                        break;
                }
                c->pkt_off[i] = pos;
                c->pkt_size[i] = v;
                pos += v;
                if (v > c->max_packet)
                    c->max_packet = v;
            }
        }
    }
    free(d); // `pakt` pointed into it
    return c;
}

static void caf_packet(caf_file *c, uint32_t i, const uint8_t **p, uint32_t *size) {
    if (c->fmt.mBytesPerPacket) {
        *p = c->data + (size_t)i * c->fmt.mBytesPerPacket;
        *size = c->fmt.mBytesPerPacket;
    } else {
        *p = c->data + c->pkt_off[i];
        *size = c->pkt_size[i];
    }
}

// MPEG-4 ES descriptor (magic cookie) -> AudioSpecificConfig: object type, rate, channels.
static void aac_config(const uint8_t *cookie, uint32_t size, int *rate, int *ch) {
    static const int rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
                                16000, 12000, 11025, 8000,  7350};
    for (uint32_t i = 0; i + 2 < size; i++) {
        if (cookie[i] != 0x05) // DecoderSpecificInfo tag
            continue;
        uint32_t j = i + 1, len = 0;
        for (int k = 0; k < 4 && j < size; k++) {
            uint8_t b = cookie[j++];
            len = len << 7 | (b & 0x7F);
            if (!(b & 0x80))
                break;
        }
        if (len >= 2 && j + 1 < size) {
            int idx = (cookie[j] & 7) << 1 | cookie[j + 1] >> 7;
            if (idx < 13)
                *rate = rates[idx];
            *ch = (cookie[j + 1] >> 3) & 0xF;
            return;
        }
    }
}

// ================================================================ IMA4 (Apple IMA ADPCM, 34-byte packets)

static const int ima_steps[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
    544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
    9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const int ima_index[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};

// One channel block: 2-byte header + 32 bytes -> 64 samples written with stride `stride`.
static void ima4_block(const uint8_t *b, int16_t *out, int stride) {
    int hdr = b[0] << 8 | b[1];
    int pred = (int16_t)(hdr & 0xFF80), idx = hdr & 0x7F;
    if (idx > 88)
        idx = 88;
    for (int i = 0; i < 64; i++) {
        int n = (b[2 + i / 2] >> ((i & 1) * 4)) & 0xF;
        int step = ima_steps[idx];
        int diff = step >> 3;
        if (n & 1)
            diff += step >> 2;
        if (n & 2)
            diff += step >> 1;
        if (n & 4)
            diff += step;
        if (n & 8)
            diff = -diff;
        pred += diff;
        pred = pred < -32768 ? -32768 : pred > 32767 ? 32767 : pred;
        idx += ima_index[n];
        idx = idx < 0 ? 0 : idx > 88 ? 88 : idx;
        out[i * stride] = (int16_t)pred;
    }
}

// Decode `n` IMA4 packets (64 frames each, interleaved output).
static void ima4_decode(const uint8_t *src, uint32_t n, int ch, int16_t *out) {
    for (uint32_t p = 0; p < n; p++)
        for (int c = 0; c < ch; c++)
            ima4_block(src + (p * ch + c) * 34, out + p * 64 * ch + c, ch);
}

// Whole file -> interleaved s16 (IMA4 or 16-bit LPCM). Returns frames.
static int16_t *caf_decode_all(caf_file *c, int64_t *frames_out) {
    int ch = c->fmt.mChannelsPerFrame ? c->fmt.mChannelsPerFrame : 1;
    int16_t *pcm = NULL;
    int64_t frames = 0;
    if (c->fmt.mFormatID == FOURCC('i', 'm', 'a', '4')) {
        frames = (int64_t)c->npackets * 64;
        pcm = malloc(frames * ch * 2 + 2);
        ima4_decode(c->data, c->npackets, ch, pcm);
    } else if (c->fmt.mFormatID == FOURCC('l', 'p', 'c', 'm') && c->fmt.mBitsPerChannel == 16) {
        frames = c->data_size / (2 * ch);
        pcm = malloc(frames * ch * 2 + 2);
        const uint8_t *s = c->data;
        int big = !(c->fmt.mFormatFlags & 2); // kAudioFormatFlagIsLittleEndian = 2 (CAF default: big)
        for (int64_t i = 0; i < frames * ch; i++)
            pcm[i] = big ? (int16_t)(s[i * 2] << 8 | s[i * 2 + 1]) : (int16_t)(s[i * 2] | s[i * 2 + 1] << 8);
    } else {
        l_warn("CAF: %s: unsupported format for full decode", c->path);
    }
    if (c->valid_frames > 0 && c->valid_frames + c->priming <= frames) {
        if (c->priming)
            memmove(pcm, pcm + c->priming * ch, c->valid_frames * ch * 2);
        frames = c->valid_frames;
    }
    *frames_out = frames;
    return pcm;
}

// ================================================================ AAC (sceAudiodec)

typedef struct {
    int ok, ch, rate;
    SceAudiodecCtrl ctrl;
    SceAudiodecInfo info;
    uint8_t *es;   // 0x100-aligned input
    int16_t *pcm;  // 0x100-aligned output
} aac_dec;

static int aac_lib_ready;

static int aac_open(aac_dec *d, int rate, int ch) {
    if (aac_lib_ready == 0) {
        sceSysmoduleLoadModule(SCE_SYSMODULE_AUDIOCODEC);
        SceAudiodecInitParam ip;
        memset(&ip, 0, sizeof(ip));
        ip.size = sizeof(ip.aac);
        ip.aac.size = sizeof(ip.aac);
        ip.aac.totalStreams = 4;
        int r = sceAudiodecInitLibrary(SCE_AUDIODEC_TYPE_AAC, &ip);
        aac_lib_ready = r >= 0 ? 1 : -1;
        l_info("audio: sceAudiodecInitLibrary(AAC) = 0x%08X", r);
    }
    if (aac_lib_ready < 0)
        return 0;
    memset(d, 0, sizeof(*d));
    d->es = memalign(0x100, SCE_AUDIODEC_AAC_MAX_ES_SIZE + 0x100);
    d->pcm = memalign(0x100, SCE_AUDIODEC_AAC_MAX_SAMPLES * 2 * 2);
    d->info.aac.size = sizeof(d->info.aac);
    d->info.aac.isAdts = 0;
    d->info.aac.ch = ch;
    d->info.aac.samplingRate = rate;
    d->info.aac.isSbr = 0;
    d->ctrl.size = sizeof(d->ctrl);
    d->ctrl.wordLength = SCE_AUDIODEC_WORD_LENGTH_16BITS;
    d->ctrl.pInfo = &d->info;
    d->ctrl.pEs = d->es;
    d->ctrl.maxEsSize = SCE_AUDIODEC_AAC_MAX_ES_SIZE;
    d->ctrl.pPcm = d->pcm;
    d->ctrl.maxPcmSize = SCE_AUDIODEC_AAC_MAX_SAMPLES * 2 * 2;
    int r = sceAudiodecCreateDecoder(&d->ctrl, SCE_AUDIODEC_TYPE_AAC);
    l_info("audio: AAC decoder %d Hz %d ch -> 0x%08X", rate, ch, r);
    if (r < 0) {
        free(d->es);
        free(d->pcm);
        d->es = NULL, d->pcm = NULL;
        return 0;
    }
    d->ok = 1, d->ch = ch, d->rate = rate;
    return 1;
}

static void aac_close(aac_dec *d) {
    if (d->ok)
        sceAudiodecDeleteDecoder(&d->ctrl);
    free(d->es);
    free(d->pcm);
    memset(d, 0, sizeof(*d));
}

// One access unit -> frames written to out (interleaved, d->ch channels). 0 on error.
static int aac_decode(aac_dec *d, const uint8_t *pkt, uint32_t size, int16_t *out) {
    static int errors;
    if (!d->ok || size > SCE_AUDIODEC_AAC_MAX_ES_SIZE)
        return 0;
    memcpy(d->es, pkt, size);
    memset(d->es + size, 0, 16);
    d->ctrl.pEs = d->es;
    d->ctrl.inputEsSize = size;
    int r = sceAudiodecDecode(&d->ctrl);
    if (r < 0) {
        if (errors++ < 5)
            l_warn("audio: sceAudiodecDecode = 0x%08X", r);
        return 0;
    }
    int frames = d->ctrl.outputPcmSize / (2 * d->ch);
    memcpy(out, d->pcm, frames * 2 * d->ch);
    return frames;
}

// ================================================================ OpenAL

#define AL_SOURCE_STATE 0x1010
#define AL_INITIAL 0x1011
#define AL_PLAYING 0x1012
#define AL_PAUSED 0x1013
#define AL_STOPPED 0x1014
#define AL_BUFFER 0x1009
#define AL_LOOPING 0x1007
#define AL_GAIN 0x100A
#define AL_PITCH 0x1003
#define AL_FORMAT_MONO8 0x1100
#define AL_FORMAT_MONO16 0x1101
#define AL_FORMAT_STEREO8 0x1102
#define AL_FORMAT_STEREO16 0x1103
#define AL_BUFFERS_QUEUED 0x1015
#define AL_BUFFERS_PROCESSED 0x1016
#define AL_QUEUE_MAX 32
#define MAX_AL 256

typedef struct {
    int used;
    int16_t *data; // interleaved s16
    int frames, channels, freq;
} al_buffer;
typedef struct {
    int used, buffer, looping, state;
    float gain, pitch;
    double pos; // in buffer frames
    // streaming: alSourceQueueBuffers; `buffer` is queue[qcur] while the queue is in use
    int queue[AL_QUEUE_MAX], qn, qcur;
} al_source;
static al_buffer buffers[MAX_AL];
static al_source sources[MAX_AL];
static int dummy_device, dummy_context;

static void *alc_OpenDevice(const char *name) {
    mixer_start();
    return &dummy_device;
}
static void *alc_CreateContext(void *dev, const int *attrs) { return &dummy_context; }
static int alc_MakeContextCurrent(void *ctx) { return 1; }
static void alc_noop(void *ctx) {}
static int al_GetError(void) { return 0; }

static void gen(int n, unsigned *ids, int is_source) {
    pthread_mutex_lock(&mix_lock);
    for (int i = 0; i < n; i++) {
        ids[i] = 0;
        for (int k = 1; k < MAX_AL; k++) {
            int *used = is_source ? &sources[k].used : &buffers[k].used;
            if (!*used) {
                *used = 1;
                ids[i] = k;
                if (is_source)
                    sources[k] = (al_source){.used = 1, .state = AL_INITIAL, .gain = 1.0f, .pitch = 1.0f};
                break;
            }
        }
    }
    pthread_mutex_unlock(&mix_lock);
}
static void al_GenBuffers(int n, unsigned *ids) { gen(n, ids, 0); }
static void al_GenSources(int n, unsigned *ids) { gen(n, ids, 1); }
static void al_DeleteBuffers(int n, const unsigned *ids) {
    pthread_mutex_lock(&mix_lock);
    for (int i = 0; i < n; i++)
        if (ids[i] && ids[i] < MAX_AL) {
            for (int s = 1; s < MAX_AL; s++) // a source still referencing it stops
                if (sources[s].used && sources[s].buffer == (int)ids[i])
                    sources[s].buffer = 0, sources[s].state = AL_STOPPED;
            free(buffers[ids[i]].data);
            memset(&buffers[ids[i]], 0, sizeof(al_buffer));
        }
    pthread_mutex_unlock(&mix_lock);
}
static void al_DeleteSources(int n, const unsigned *ids) {
    pthread_mutex_lock(&mix_lock);
    for (int i = 0; i < n; i++)
        if (ids[i] && ids[i] < MAX_AL)
            sources[ids[i]].used = 0, sources[ids[i]].state = AL_STOPPED;
    pthread_mutex_unlock(&mix_lock);
}
static void al_BufferData(unsigned b, int format, const void *data, int size, int freq) {
    {
        static int n;
        if (n++ < 12)
            l_debug("audio: alBufferData(%u, fmt 0x%X, %d bytes, %d Hz)", b, format, size, freq);
    }
    if (!b || b >= MAX_AL)
        return;
    int ch = (format == AL_FORMAT_STEREO8 || format == AL_FORMAT_STEREO16) ? 2 : 1;
    int bits = (format == AL_FORMAT_MONO8 || format == AL_FORMAT_STEREO8) ? 8 : 16;
    int frames = size / (ch * bits / 8);
    int16_t *pcm = malloc(frames * ch * 2 + 2);
    if (bits == 16)
        memcpy(pcm, data, frames * ch * 2);
    else
        for (int i = 0; i < frames * ch; i++)
            pcm[i] = (int16_t)((((const uint8_t *)data)[i] - 128) << 8);
    pthread_mutex_lock(&mix_lock);
    al_buffer *buf = &buffers[b];
    free(buf->data);
    buf->used = 1;
    buf->data = pcm;
    buf->frames = frames, buf->channels = ch, buf->freq = freq > 0 ? freq : 22050;
    pthread_mutex_unlock(&mix_lock);
}
static void al_Sourcei(unsigned s, int param, int v) {
    if (!s || s >= MAX_AL)
        return;
    pthread_mutex_lock(&mix_lock);
    if (param == AL_BUFFER) {
        sources[s].buffer = v;
        sources[s].pos = 0;
        sources[s].qn = sources[s].qcur = 0; // AL_BUFFER replaces any queue
    } else if (param == AL_LOOPING)
        sources[s].looping = v;
    pthread_mutex_unlock(&mix_lock);
}
SOFTFP static void al_Sourcef(unsigned s, int param, float v) {
    if (!s || s >= MAX_AL)
        return;
    if (param == AL_GAIN)
        sources[s].gain = v < 0 ? 0 : v;
    else if (param == AL_PITCH)
        sources[s].pitch = v <= 0 ? 1.0f : v;
}
static void al_GetSourcei(unsigned s, int param, int *v) {
    *v = 0;
    if (s && s < MAX_AL && param == AL_SOURCE_STATE)
        *v = sources[s].state;
    else if (s && s < MAX_AL && param == AL_BUFFER)
        *v = sources[s].buffer;
    else if (s && s < MAX_AL && param == AL_LOOPING)
        *v = sources[s].looping;
    else if (s && s < MAX_AL && param == AL_BUFFERS_QUEUED)
        *v = sources[s].qn;
    else if (s && s < MAX_AL && param == AL_BUFFERS_PROCESSED)
        *v = sources[s].state == AL_STOPPED ? sources[s].qn : sources[s].qcur;
}
static void al_SourceQueueBuffers(unsigned s, int n, const unsigned *ids) {
    if (!s || s >= MAX_AL || !ids)
        return;
    pthread_mutex_lock(&mix_lock);
    al_source *src = &sources[s];
    for (int i = 0; i < n && src->qn < AL_QUEUE_MAX; i++)
        src->queue[src->qn++] = ids[i];
    if (src->state != AL_PLAYING && src->state != AL_PAUSED && src->qn) {
        src->qcur = 0;
        src->buffer = src->queue[0];
        src->pos = 0;
    }
    pthread_mutex_unlock(&mix_lock);
}
static void al_SourceUnqueueBuffers(unsigned s, int n, unsigned *ids) {
    if (!s || s >= MAX_AL || !ids)
        return;
    pthread_mutex_lock(&mix_lock);
    al_source *src = &sources[s];
    int processed = src->state == AL_STOPPED ? src->qn : src->qcur;
    if (n > processed)
        n = processed;
    for (int i = 0; i < n; i++)
        ids[i] = src->queue[i];
    memmove(src->queue, src->queue + n, (src->qn - n) * sizeof(int));
    src->qn -= n;
    src->qcur = src->qcur > n ? src->qcur - n : 0;
    if (src->state == AL_STOPPED)
        src->qcur = 0;
    pthread_mutex_unlock(&mix_lock);
}
static void al_SourcePause(unsigned s) {
    if (s && s < MAX_AL && sources[s].state == AL_PLAYING)
        sources[s].state = AL_PAUSED;
}
static int al_IsSource(unsigned s) { return s && s < MAX_AL && sources[s].used; }
static int al_IsBuffer(unsigned b) { return b == 0 || (b < MAX_AL && buffers[b].used); }
static void al_noop(void) {}
SOFTFP static void al_noop_f(int a, float b) {}
SOFTFP static void al_noop_if(unsigned a, int b, float c) {}
SOFTFP static void al_noop_i3f(unsigned a, int b, float x, float y, float z) {}
static void al_SourcePlay(unsigned s) {
    {
        static int n;
        if (n++ < 12)
            l_debug("audio: alSourcePlay(%u) buffer %d queued %d gain %.2f", s, s < MAX_AL ? sources[s].buffer : -1,
                   s < MAX_AL ? sources[s].qn : -1, s < MAX_AL ? sources[s].gain : 0.0f);
    }
    if (!s || s >= MAX_AL)
        return;
    pthread_mutex_lock(&mix_lock);
    al_source *src = &sources[s];
    if (src->state != AL_PAUSED) { // resume keeps the position; otherwise restart from the first queued buffer
        src->pos = 0;
        if (src->qn) {
            src->qcur = 0;
            src->buffer = src->queue[0];
        }
    }
    src->state = AL_PLAYING;
    pthread_mutex_unlock(&mix_lock);
}
static void al_SourceStop(unsigned s) {
    if (!s || s >= MAX_AL)
        return;
    pthread_mutex_lock(&mix_lock);
    sources[s].state = AL_STOPPED;
    sources[s].pos = 0;
    pthread_mutex_unlock(&mix_lock);
}

static void al_SourceRewind(unsigned s) {
    if (!s || s >= MAX_AL)
        return;
    pthread_mutex_lock(&mix_lock);
    sources[s].state = AL_INITIAL;
    sources[s].pos = 0;
    if (sources[s].qn) {
        sources[s].qcur = 0;
        sources[s].buffer = sources[s].queue[0];
    }
    pthread_mutex_unlock(&mix_lock);
}

// ================================================================ AudioFile / ExtAudioFile

typedef struct {
    caf_file *c;
    asbd client;
    int16_t *pcm; // ExtAudioFile: whole file decoded on first read
    int64_t pcm_frames, pos;
} afile;

static afile *afile_open(id url) {
    const char *path = ns_cstr((id)msg(url, "path"));
    caf_file *c = caf_open(path);
    if (!c)
        return NULL;
    afile *f = calloc(1, sizeof(afile));
    f->c = c;
    return f;
}

// AudioFileOpenWithCallbacks(client, read, write, getSize, setSize, typeHint, &file): the whole stream is read
// through the guest callbacks, then parsed like a file. read(client, SInt64 pos, UInt32 n, void *buf, UInt32 *got)
// (iOS passes the 64-bit position in r1:r2), getSize(client) -> SInt64.
static int af_openWithCallbacks(void *client, void *readf, void *writef, void *sizef, void *setsizef, uint32_t hint,
                                afile **out) {
    *out = NULL;
    if (!readf || !sizef)
        return -50; // paramErr
    uint32_t size = call_guest(sizef, (uint32_t)client, 0, 0, 0);
    if (!size || size > (64u << 20))
        return -38; // kAudioFileNotOpenError-style
    uint8_t *d = malloc(size);
    uint32_t pos = 0;
    while (pos < size) {
        uint32_t got = 0, want = size - pos > 65536 ? 65536 : size - pos;
        int err = (int)call_guest6(readf, (uint32_t)client, pos, 0, want, (uint32_t)(d + pos), (uint32_t)&got);
        if (err || !got)
            break;
        pos += got;
    }
    char name[48], magic[5] = {0};
    snprintf(name, sizeof(name), "<callbacks %p>", client);
    memcpy(magic, d, pos >= 4 ? 4 : pos);
    caf_file *c = caf_parse(d, pos, name); // takes ownership of d
    if (!c) {
        l_warn("AudioFileOpenWithCallbacks: unsupported data (%u bytes, '%s')", (unsigned)pos, magic);
        return 0x7479703F; // kAudioFileUnsupportedFileTypeError 'typ?'
    }
    afile *f = calloc(1, sizeof(afile));
    f->c = c;
    *out = f;
    return 0;
}
static int af_open(id url, int perms, int hint, afile **out) {
    afile *f = afile_open(url);
    *out = f;
    return f ? 0 : -43; // fnfErr
}
static int af_close(afile *f) {
    if (f) {
        caf_free(f->c);
        free(f->pcm);
        free(f);
    }
    return 0;
}
static void put_size(uint32_t *size, void *out, const void *src, uint32_t n) {
    if (out)
        memcpy(out, src, *size < n ? *size : n);
    *size = n;
}
static int af_getProperty(afile *f, uint32_t pid, uint32_t *size, void *out) {
    if (!f || !size)
        return -1;
    caf_file *c = f->c;
    switch (pid) {
    case FOURCC('d', 'f', 'm', 't'):
        put_size(size, out, &c->fmt, sizeof(asbd));
        return 0;
    case FOURCC('m', 'g', 'i', 'c'):
        if (!c->cookie_size) {
            *size = 0;
            return FOURCC('p', 't', 'y', '?'); // kAudioFileUnsupportedPropertyError
        }
        put_size(size, out, c->cookie, c->cookie_size);
        return 0;
    case FOURCC('p', 'c', 'n', 't'): {
        uint64_t v = c->npackets;
        put_size(size, out, &v, 8);
        return 0;
    }
    case FOURCC('b', 'c', 'n', 't'): {
        uint64_t v = c->data_size;
        put_size(size, out, &v, 8);
        return 0;
    }
    case FOURCC('p', 'k', 'u', 'b'):
    case FOURCC('p', 's', 'z', 'e'): {
        uint32_t v = c->max_packet;
        put_size(size, out, &v, 4);
        return 0;
    }
    case FOURCC('p', 'n', 'f', 'o'): {
        struct {
            int64_t valid;
            int32_t priming, remainder;
        } v = {c->valid_frames, c->priming, c->remainder};
        put_size(size, out, &v, sizeof(v));
        return 0;
    }
    }
    l_warn("AudioFileGetProperty('%c%c%c%c') unsupported", pid >> 24, (pid >> 16) & 0xFF, (pid >> 8) & 0xFF,
           pid & 0xFF);
    if (out)
        memset(out, 0, *size);
    return FOURCC('p', 't', 'y', '?');
}
typedef struct {
    int64_t mStartOffset;
    uint32_t mVariableFramesInPacket, mDataByteSize;
} packet_desc;
static int af_readPackets(afile *f, int cache, uint32_t *bytes, packet_desc *descs, int64_t start, uint32_t *packets,
                          void *buf) {
    if (!(f && bytes && packets && buf))
        return AF_ERR_INVALID;
    uint32_t n = *packets, done = 0, pos = 0;
    caf_file *c = f->c;
    for (; done < n && start + done < c->npackets; done++) {
        const uint8_t *p;
        uint32_t sz;
        caf_packet(c, (uint32_t)(start + done), &p, &sz);
        memcpy((uint8_t *)buf + pos, p, sz);
        if (descs)
            descs[done] = (packet_desc){pos, 0, sz};
        pos += sz;
    }
    *bytes = pos;
    *packets = done;
    return 0;
}
static int af_readBytes(afile *f, int cache, int64_t start, uint32_t *bytes, void *buf) {
    if (!(f && bytes && buf))
        return AF_ERR_INVALID;
    caf_file *c = f->c;
    uint32_t n = *bytes;
    if (start >= c->data_size)
        n = 0;
    else if (start + n > c->data_size)
        n = c->data_size - (uint32_t)start;
    memcpy(buf, c->data + start, n);
    *bytes = n;
    return 0;
}

static int ext_open(id url, afile **out) { return af_open(url, 1, 0, out); }
static int ext_dispose(afile *f) { return af_close(f); }
static int ext_getProperty(afile *f, uint32_t pid, uint32_t *size, void *out) {
    if (!f || !size)
        return -1;
    if (pid == FOURCC('f', 'f', 'm', 't')) {
        put_size(size, out, &f->c->fmt, sizeof(asbd));
        return 0;
    }
    if (pid == FOURCC('c', 'f', 'm', 't')) {
        put_size(size, out, &f->client, sizeof(asbd));
        return 0;
    }
    if (pid == FOURCC('#', 'f', 'r', 'm')) {
        int64_t v = f->c->valid_frames;
        put_size(size, out, &v, 8);
        return 0;
    }
    return af_getProperty(f, pid, size, out);
}
static int ext_setProperty(afile *f, uint32_t pid, uint32_t size, const void *in) {
    if (!(f && in))
        return AF_ERR_INVALID;
    if (f && pid == FOURCC('c', 'f', 'm', 't'))
        memcpy(&f->client, in, size < sizeof(asbd) ? size : sizeof(asbd));
    return 0;
}
typedef struct {
    uint32_t mNumberChannels, mDataByteSize;
    void *mData;
} audio_buffer;
typedef struct {
    uint32_t mNumberBuffers;
    audio_buffer mBuffers[1];
} audio_buffer_list;
// Output: 16-bit interleaved with the client channel count (the game asks for the file's).
static int ext_read(afile *f, uint32_t *frames, audio_buffer_list *abl) {
    if (!(f && frames && abl && abl->mNumberBuffers))
        return AF_ERR_INVALID;
    if (!f->pcm)
        f->pcm = caf_decode_all(f->c, &f->pcm_frames);
    int fch = f->c->fmt.mChannelsPerFrame ? f->c->fmt.mChannelsPerFrame : 1;
    int cch = f->client.mChannelsPerFrame ? f->client.mChannelsPerFrame : fch;
    int64_t n = *frames;
    if (abl && abl->mNumberBuffers && abl->mBuffers[0].mDataByteSize)
        n = n < abl->mBuffers[0].mDataByteSize / (2 * cch) ? n : abl->mBuffers[0].mDataByteSize / (2 * cch);
    if (n > f->pcm_frames - f->pos)
        n = f->pcm_frames - f->pos;
    if (n < 0 || !f->pcm)
        n = 0;
    int16_t *dst = abl->mBuffers[0].mData;
    const int16_t *src = f->pcm + f->pos * fch;
    for (int64_t i = 0; i < n; i++)
        for (int c = 0; c < cch; c++)
            dst[i * cch + c] = src[i * fch + (c < fch ? c : fch - 1)];
    f->pos += n;
    *frames = (uint32_t)n;
    abl->mBuffers[0].mDataByteSize = (uint32_t)(n * 2 * cch);
    return 0;
}

// ================================================================ AudioQueue

typedef struct {
    uint32_t mAudioDataBytesCapacity;
    void *mAudioData;
    uint32_t mAudioDataByteSize;
    void *mUserData;
    uint32_t mPacketDescriptionCapacity;
    void *mPacketDescriptions;
    uint32_t mPacketDescriptionCount;
} aq_buffer;

#define AQ_IS_RUNNING FOURCC('a', 'q', 'r', 'n')
#define AQ_MAGIC_COOKIE FOURCC('a', 'q', 'm', 'c')
#define AQ_RING (22050 * 6) // frames
#define AQ_PENDING 16

typedef struct aqueue {
    asbd fmt;
    void *callback, *user;
    void *listener, *listener_user;
    int running, draining, notify_stopped;
    float volume;
    int ch, rate;
    aac_dec dec;
    int16_t *ring; // stereo frames
    uint64_t wr, rd;
    double frac;
    struct {
        aq_buffer *b;
        uint8_t *data;       // copy of the compressed bytes (the game reuses b right away on iOS too)
        packet_desc *descs;  // copy of the packet descriptions
        uint32_t size, ndesc, trim_s, trim_e;
        int decoded;
        uint32_t seq; // unique id: audio_poll may shift entries while one is being decoded
        uint64_t end; // ring position after this buffer (valid once decoded)
    } pending[AQ_PENDING];
    int npending;
    int reconfig, new_rate, new_ch; // decoder reconfiguration requested by a magic cookie
    struct aqueue *next;
} aqueue;

static aqueue *queues;

static void aq_notify_running(aqueue *q, uint32_t running) {
    if (q->listener)
        call_guest(q->listener, (uint32_t)q->listener_user, (uint32_t)q, AQ_IS_RUNNING, 0);
}

static int aq_newOutput(const asbd *fmt, void *cb, void *user, void *rl, void *mode, uint32_t flags, aqueue **out) {
    mixer_start();
    aqueue *q = calloc(1, sizeof(aqueue));
    q->fmt = *fmt;
    q->callback = cb;
    q->user = user;
    q->volume = 1.0f;
    q->ch = fmt->mChannelsPerFrame ? fmt->mChannelsPerFrame : 2;
    q->rate = fmt->mSampleRate > 0 ? (int)fmt->mSampleRate : 22050;
    q->ring = malloc(AQ_RING * 2 * sizeof(int16_t));
    pthread_mutex_lock(&mix_lock);
    q->next = queues;
    queues = q;
    pthread_mutex_unlock(&mix_lock);
    *out = q;
    l_info("AudioQueueNewOutput %p: '%c%c%c%c' %d Hz %d ch", q, fmt->mFormatID >> 24, (fmt->mFormatID >> 16) & 0xFF,
           (fmt->mFormatID >> 8) & 0xFF, fmt->mFormatID & 0xFF, q->rate, q->ch);
    return 0;
}
static int aq_allocateBuffer(aqueue *q, uint32_t size, aq_buffer **out) {
    if (!(q && out))
        return AQ_ERR_INVALID;
    aq_buffer *b = calloc(1, sizeof(aq_buffer));
    b->mAudioDataBytesCapacity = size;
    b->mAudioData = calloc(1, size);
    *out = b;
    return 0;
}

// Append decoded frames (q->ch channels) to the ring as stereo. Caller holds mix_lock.
static void aq_push(aqueue *q, const int16_t *pcm, int frames) {
    for (int i = 0; i < frames; i++) {
        if (q->wr - q->rd >= AQ_RING)
            return; // full: drop (shouldn't happen with the game's buffer sizes)
        int16_t l = pcm[i * q->ch], r = q->ch > 1 ? pcm[i * q->ch + 1] : l;
        uint32_t w = (uint32_t)(q->wr % AQ_RING);
        q->ring[w * 2] = l, q->ring[w * 2 + 1] = r;
        q->wr++;
    }
}

// Decoding runs on its own thread (dec_lock is held while an entry is being decoded, so the main thread can
// wait for it before flushing / disposing a queue). Decoding on the main thread cost a frame about once a
// second on the console (dozens of AAC frames per buffer).
static pthread_mutex_t dec_lock = PTHREAD_MUTEX_INITIALIZER;
static SceUID dec_sema = -1;
static uint32_t dec_seq;

static void aq_free_entry(aqueue *q, int i) {
    free(q->pending[i].data);
    free(q->pending[i].descs);
    q->pending[i].data = NULL, q->pending[i].descs = NULL;
}

// Decode one buffer into tmp (q->ch channels). Called by the decode thread with dec_lock held.
typedef struct {
    const uint8_t *data;
    const packet_desc *descs;
    uint32_t size, ndesc;
} decode_job;
static int aq_decode_entry(aqueue *q, const decode_job *j, int16_t *tmp, int cap) {
    int frames = 0;
    const uint8_t *data = j->data;
    uint32_t fmt = q->fmt.mFormatID;
    if (fmt == FOURCC('a', 'a', 'c', ' ')) {
        if (q->reconfig || (!q->dec.ok && q->dec.rate != -1)) {
            int rate = q->reconfig ? q->new_rate : q->rate, ch = q->reconfig ? q->new_ch : q->ch;
            q->reconfig = 0;
            aac_close(&q->dec);
            q->rate = rate, q->ch = ch;
            if (!aac_open(&q->dec, rate, ch))
                q->dec.rate = -1; // don't retry
        }
        static int16_t pcm[SCE_AUDIODEC_AAC_MAX_SAMPLES * 2];
        for (uint32_t k = 0; k < j->ndesc && frames + 2048 <= cap; k++) {
            const packet_desc *d = &j->descs[k];
            if (d->mStartOffset + d->mDataByteSize > j->size)
                break;
            int n = aac_decode(&q->dec, data + d->mStartOffset, d->mDataByteSize, pcm);
            memcpy(tmp + frames * q->ch, pcm, n * q->ch * 2);
            frames += n;
        }
    } else if (fmt == FOURCC('i', 'm', 'a', '4')) {
        uint32_t np = j->size / (34 * q->ch);
        if (np * 64 > (uint32_t)cap)
            np = cap / 64;
        ima4_decode(data, np, q->ch, tmp);
        frames = np * 64;
    } else if (fmt == FOURCC('l', 'p', 'c', 'm')) {
        frames = j->size / (2 * q->ch);
        if (frames > cap)
            frames = cap;
        memcpy(tmp, data, frames * 2 * q->ch);
    }
    return frames;
}

static int decode_thread(SceSize args, void *argp) {
    static int16_t tmp[22050 * 2 * 4];
    for (;;) {
        sceKernelWaitSema(dec_sema, 1, NULL);
        for (;;) { // decode everything that is waiting, oldest first per queue
            pthread_mutex_lock(&dec_lock);
            aqueue *q = NULL;
            decode_job job;
            uint32_t seq = 0;
            int ts = 0, te = 0;
            pthread_mutex_lock(&mix_lock); // snapshot the entry: audio_poll may shift the list meanwhile
            for (aqueue *it = queues; it && !q; it = it->next)
                for (int i = 0; i < it->npending; i++)
                    if (!it->pending[i].decoded) {
                        q = it;
                        job = (decode_job){it->pending[i].data, it->pending[i].descs, it->pending[i].size,
                                           it->pending[i].ndesc};
                        seq = it->pending[i].seq, ts = it->pending[i].trim_s, te = it->pending[i].trim_e;
                        break;
                    }
            pthread_mutex_unlock(&mix_lock);
            if (!q) {
                pthread_mutex_unlock(&dec_lock);
                break;
            }
            int cap = sizeof(tmp) / sizeof(tmp[0]) / (q->ch ? q->ch : 2);
            int frames = aq_decode_entry(q, &job, tmp, cap); // undecoded data is freed only under dec_lock
            int s0 = ts < frames ? ts : frames;
            int e0 = te < frames - s0 ? te : frames - s0;
            int n = frames - s0 - e0;
            for (;;) { // wait for room in the ring instead of dropping audio
                pthread_mutex_lock(&mix_lock);
                if (q->wr - q->rd + n <= AQ_RING || !q->running) {
                    aq_push(q, tmp + s0 * q->ch, n);
                    for (int i = 0; i < q->npending; i++) // find it again: earlier entries may be gone
                        if (q->pending[i].seq == seq) {
                            q->pending[i].end = q->wr;
                            q->pending[i].decoded = 1;
                        }
                    pthread_mutex_unlock(&mix_lock);
                    break;
                }
                pthread_mutex_unlock(&mix_lock);
                sceKernelDelayThread(5000);
            }
            pthread_mutex_unlock(&dec_lock);
        }
    }
    return 0;
}

static void decoder_start(void) {
    if (dec_sema >= 0)
        return;
    dec_sema = sceKernelCreateSema("aq_decode", 0, 0, 1 << 20, NULL);
    SceUID th = sceKernelCreateThread("audio_decode", decode_thread, 0x10000100 + 10, 64 * 1024, 0,
                                      cpu_bg_mask(), NULL);
    if (th >= 0)
        sceKernelStartThread(th, 0, NULL);
}

static int aq_enqueue(aqueue *q, aq_buffer *b, uint32_t ndesc, const packet_desc *descs, uint32_t trim_start,
                      uint32_t trim_end, uint32_t nparams, const void *params, const void *start_time,
                      void *actual_time) {
    if (!(q && b && b->mAudioData))
        return AQ_ERR_INVALID;
    decoder_start();
    uint8_t *data = malloc(b->mAudioDataByteSize ? b->mAudioDataByteSize : 1);
    memcpy(data, b->mAudioData, b->mAudioDataByteSize);
    packet_desc *dc = NULL;
    if (ndesc && descs) {
        dc = malloc(ndesc * sizeof(packet_desc));
        memcpy(dc, descs, ndesc * sizeof(packet_desc));
    }
    pthread_mutex_lock(&mix_lock);
    if (q->npending < AQ_PENDING) {
        int i = q->npending++;
        q->pending[i].b = b;
        q->pending[i].data = data, q->pending[i].descs = dc;
        q->pending[i].size = b->mAudioDataByteSize, q->pending[i].ndesc = dc ? ndesc : 0;
        q->pending[i].trim_s = trim_start, q->pending[i].trim_e = trim_end;
        q->pending[i].decoded = 0, q->pending[i].end = 0, q->pending[i].seq = ++dec_seq;
        data = NULL, dc = NULL;
    }
    pthread_mutex_unlock(&mix_lock);
    free(data); // only if the pending list was full
    free(dc);
    sceKernelSignalSema(dec_sema, 1);
    return 0;
}
static int aq_enqueueSimple(aqueue *q, aq_buffer *b, uint32_t ndesc, const packet_desc *descs) {
    return aq_enqueue(q, b, ndesc, descs, 0, 0, 0, NULL, NULL, NULL);
}

static int aq_getProperty(aqueue *q, uint32_t pid, void *out, uint32_t *size) {
    if (!(q))
        return AQ_ERR_INVALID;
    if (out && size)
        memset(out, 0, *size);
    if (pid == AQ_IS_RUNNING && out && size && *size >= 4)
        *(uint32_t *)out = q->running;
    return 0;
}
static int aq_setProperty(aqueue *q, uint32_t pid, const void *data, uint32_t size) {
    if (!(q))
        return AQ_ERR_INVALID;
    if (pid == AQ_MAGIC_COOKIE && q->fmt.mFormatID == FOURCC('a', 'a', 'c', ' ')) {
        int rate = q->rate, ch = q->ch;
        aac_config(data, size, &rate, &ch);
        if (ch < 1 || ch > 2)
            ch = q->ch;
        pthread_mutex_lock(&dec_lock); // applied by the decode thread before its next buffer
        if (!q->dec.ok || rate != q->dec.rate || ch != q->dec.ch)
            q->reconfig = 1, q->new_rate = rate, q->new_ch = ch;
        pthread_mutex_unlock(&dec_lock);
    }
    return 0;
}
static int aq_addListener(aqueue *q, uint32_t pid, void *proc, void *user) {
    if (!(q))
        return AQ_ERR_INVALID;
    if (pid == AQ_IS_RUNNING) {
        q->listener = proc;
        q->listener_user = user;
    }
    return 0;
}
static int aq_start(aqueue *q, const void *when) {
    if (!(q))
        return AQ_ERR_INVALID;
    l_info("AudioQueueStart %p", q);
    pthread_mutex_lock(&mix_lock);
    q->running = 1, q->draining = 0;
    pthread_mutex_unlock(&mix_lock);
    aq_notify_running(q, 1);
    return 0;
}
static void aq_flush(aqueue *q) { // caller holds dec_lock + mix_lock
    q->rd = q->wr = 0;
    q->frac = 0;
    for (int i = 0; i < q->npending; i++)
        aq_free_entry(q, i);
    q->npending = 0;
}
static int aq_stop(aqueue *q, int immediate) {
    if (!(q))
        return AQ_ERR_INVALID;
    int was = q->running;
    pthread_mutex_lock(&dec_lock);
    pthread_mutex_lock(&mix_lock);
    if (immediate) {
        q->running = 0;
        aq_flush(q);
    } else if (q->running)
        q->draining = 1; // stops (and notifies) once everything queued has played
    pthread_mutex_unlock(&mix_lock);
    pthread_mutex_unlock(&dec_lock);
    if (immediate && was)
        aq_notify_running(q, 0);
    return 0;
}
static int aq_reset(aqueue *q) {
    if (!(q))
        return AQ_ERR_INVALID;
    pthread_mutex_lock(&dec_lock);
    pthread_mutex_lock(&mix_lock);
    aq_flush(q);
    pthread_mutex_unlock(&mix_lock);
    pthread_mutex_unlock(&dec_lock);
    return 0;
}
static int aq_dispose(aqueue *q, int immediate) {
    if (!(q))
        return AQ_ERR_INVALID;
    pthread_mutex_lock(&dec_lock); // the decode thread is not using q after this
    pthread_mutex_lock(&mix_lock);
    for (aqueue **p = &queues; *p; p = &(*p)->next)
        if (*p == q) {
            *p = q->next;
            break;
        }
    for (int i = 0; i < q->npending; i++)
        aq_free_entry(q, i);
    pthread_mutex_unlock(&mix_lock);
    pthread_mutex_unlock(&dec_lock);
    aac_close(&q->dec);
    free(q->ring);
    free(q);
    return 0;
}
static int aq_freeBuffer(aqueue *q, aq_buffer *b) {
    if (!(b))
        return AQ_ERR_INVALID;
    free(b->mAudioData);
    free(b->mPacketDescriptions);
    free(b);
    return 0;
}
static int aq_ok(void) { return 0; }
// AudioStreamPacketDescription = {int64 mStartOffset; uint32 mVariableFramesInPacket, mDataByteSize}: 16 bytes
static int aq_allocateBufferWithPacketDescriptions(aqueue *q, uint32_t size, uint32_t ndesc, aq_buffer **out) {
    int r = aq_allocateBuffer(q, size, out);
    if (r == 0 && ndesc) {
        (*out)->mPacketDescriptionCapacity = ndesc;
        (*out)->mPacketDescriptions = calloc(ndesc, 16);
    }
    return r;
}
// AudioTimeStamp: mSampleTime (double) at 0, mFlags at 56 (kAudioTimeStampSampleTimeValid = 1)
static int aq_getCurrentTime(aqueue *q, void *timeline, uint8_t *ts, uint8_t *discontinuity) {
    if (!q)
        return AQ_ERR_INVALID;
    if (ts) {
        memset(ts, 0, 64);
        double t = (double)q->rd;
        memcpy(ts, &t, 8);
        uint32_t flags = 1;
        memcpy(ts + 56, &flags, 4);
    }
    if (discontinuity)
        *discontinuity = 0;
    return 0;
}
static int aq_createTimeline(aqueue *q, void **out) {
    if (out)
        *out = q;
    return q ? 0 : AQ_ERR_INVALID;
}
static int aq_pause(aqueue *q) {
    if (!q)
        return AQ_ERR_INVALID;
    pthread_mutex_lock(&mix_lock);
    q->running = 0;
    pthread_mutex_unlock(&mix_lock);
    return 0;
}
static int aq_getParameter(aqueue *q, uint32_t param, float *out) {
    if (!q)
        return AQ_ERR_INVALID;
    if (out)
        *out = param == 1 ? q->volume : 0;
    return 0;
}
static int aq_removeListener(aqueue *q, uint32_t pid, void *proc, void *user) {
    if (!q)
        return AQ_ERR_INVALID;
    if (pid == AQ_IS_RUNNING && q->listener == proc)
        q->listener = NULL;
    return 0;
}
static int af_getPropertyInfo(afile *f, uint32_t pid, uint32_t *size, uint32_t *writable) {
    static uint8_t tmp[8192];
    uint32_t sz = sizeof(tmp);
    int r = af_getProperty(f, pid, &sz, tmp);
    if (size)
        *size = r == 0 ? sz : 0;
    if (writable)
        *writable = 0;
    return r;
}
SOFTFP static int aq_setParameter(aqueue *q, uint32_t param, float v) {
    if (!(q))
        return AQ_ERR_INVALID;
    if (param == 1) // kAudioQueueParam_Volume
        q->volume = v < 0 ? 0 : v > 1 ? 1 : v;
    return 0;
}

// Main run loop: hand played buffers back to the game, report drained queues.
void audio_poll(void) {
    for (;;) {
        aqueue *hit = NULL;
        aq_buffer *b = NULL;
        pthread_mutex_lock(&mix_lock);
        for (aqueue *q = queues; q && !hit; q = q->next) {
            if (q->npending && q->pending[0].decoded && q->pending[0].end <= q->rd) {
                hit = q;
                b = q->pending[0].b;
                aq_free_entry(q, 0);
                memmove(&q->pending[0], &q->pending[1], (q->npending - 1) * sizeof(q->pending[0]));
                q->npending--;
            } else if (q->notify_stopped) {
                q->notify_stopped = 0;
                hit = q;
            }
        }
        pthread_mutex_unlock(&mix_lock);
        if (!hit)
            return;
        if (b) {
            if (hit->callback)
                call_guest(hit->callback, (uint32_t)hit->user, (uint32_t)hit, (uint32_t)b, 0);
        } else
            aq_notify_running(hit, 0);
    }
}

// ================================================================ mixer

static int mixer_thread(SceSize args, void *argp) {
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, GRAIN, OUT_RATE, SCE_AUDIO_OUT_MODE_STEREO);
    l_info("audio: sceAudioOutOpenPort = 0x%08X", port);
    if (port < 0)
        return 0;
    int vol[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
    sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
    static int16_t out[2][GRAIN * 2];
    static int32_t acc[GRAIN * 2];
    int cur = 0;
    for (;;) {
        memset(acc, 0, sizeof(acc));
        pthread_mutex_lock(&mix_lock);
        for (int s = 1; s < MAX_AL; s++) {
            al_source *src = &sources[s];
            if (!src->used || src->state != AL_PLAYING)
                continue;
            al_buffer *b = (src->buffer > 0 && src->buffer < MAX_AL) ? &buffers[src->buffer] : NULL;
            if (!b || !b->data || b->frames <= 0) {
                src->state = AL_STOPPED;
                continue;
            }
            double step = (double)b->freq * src->pitch / OUT_RATE, pos = src->pos;
            int g = (int)(src->gain * 256.0f);
            for (int i = 0; i < GRAIN; i++) {
                int idx = (int)pos;
                if (idx >= b->frames) {
                    if (src->qn && src->qcur + 1 < src->qn) { // next queued buffer
                        pos -= b->frames;
                        src->qcur++;
                        src->buffer = src->queue[src->qcur];
                        al_buffer *nb = (src->buffer > 0 && src->buffer < MAX_AL) ? &buffers[src->buffer] : NULL;
                        if (!nb || !nb->data || nb->frames <= 0) {
                            src->state = AL_STOPPED;
                            break;
                        }
                        b = nb;
                        step = (double)b->freq * src->pitch / OUT_RATE;
                        idx = (int)pos;
                        if (idx >= b->frames)
                            idx = b->frames - 1;
                    } else if (!src->looping || src->qn > 1) {
                        src->state = AL_STOPPED;
                        pos = 0;
                        break;
                    } else {
                        pos -= b->frames;
                        idx = (int)pos;
                    }
                }
                int l, r;
                if (b->channels == 2)
                    l = b->data[idx * 2], r = b->data[idx * 2 + 1];
                else
                    l = r = b->data[idx];
                acc[i * 2] += l * g >> 8;
                acc[i * 2 + 1] += r * g >> 8;
                pos += step;
            }
            src->pos = pos;
        }
        for (aqueue *q = queues; q; q = q->next) {
            if (!q->running)
                continue;
            double step = (double)q->rate / OUT_RATE;
            int g = (int)(q->volume * 256.0f);
            for (int i = 0; i < GRAIN && q->rd < q->wr; i++) {
                uint32_t r = (uint32_t)(q->rd % AQ_RING);
                acc[i * 2] += q->ring[r * 2] * g >> 8;
                acc[i * 2 + 1] += q->ring[r * 2 + 1] * g >> 8;
                q->frac += step;
                while (q->frac >= 1.0 && q->rd < q->wr) {
                    q->frac -= 1.0;
                    q->rd++;
                }
            }
            int undecoded = 0;
            for (int i = 0; i < q->npending; i++)
                undecoded |= !q->pending[i].decoded;
            if (q->draining && q->rd >= q->wr && !undecoded) {
                q->running = 0, q->draining = 0;
                q->notify_stopped = 1;
            }
        }
        pthread_mutex_unlock(&mix_lock);
        int16_t *o = out[cur];
        for (int i = 0; i < GRAIN * 2; i++)
            o[i] = (int16_t)(acc[i] < -32768 ? -32768 : acc[i] > 32767 ? 32767 : acc[i]);
        sceAudioOutOutput(port, o);
        cur ^= 1;
    }
    return 0;
}

static void mixer_start(void) {
    static int started;
    if (started)
        return;
    started = 1;
    SceUID th = sceKernelCreateThread("audio_mixer", mixer_thread, 0x10000100 - 10, 64 * 1024, 0,
                                      SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (th >= 0)
        sceKernelStartThread(th, 0, NULL);
    l_info("audio: mixer thread 0x%08X", th);
}

#define F(name, fn) {"_" #name, (uintptr_t)(fn), 0}
const import_entry audio_imports[] = {
    F(alcOpenDevice, alc_OpenDevice), F(alcCreateContext, alc_CreateContext),
    F(alcMakeContextCurrent, alc_MakeContextCurrent), F(alcProcessContext, alc_noop),
    F(alcSuspendContext, alc_noop), F(alGetError, al_GetError), F(alGenBuffers, al_GenBuffers),
    F(alGenSources, al_GenSources), F(alDeleteBuffers, al_DeleteBuffers), F(alDeleteSources, al_DeleteSources),
    F(alBufferData, al_BufferData), F(alSourcei, al_Sourcei), F(alSourcef, al_Sourcef),
    F(alGetSourcei, al_GetSourcei), F(alSourcePlay, al_SourcePlay), F(alSourceStop, al_SourceStop), F(alSourceRewind, al_SourceRewind),
    F(alSourceQueueBuffers, al_SourceQueueBuffers), F(alSourceUnqueueBuffers, al_SourceUnqueueBuffers),
    F(alSourcePause, al_SourcePause), F(alIsSource, al_IsSource), F(alIsBuffer, al_IsBuffer),
    F(alDistanceModel, al_noop), F(alDopplerFactor, al_noop_f), F(alSpeedOfSound, al_noop_f),
    F(alListenerf, al_noop_f), F(alSource3f, al_noop_i3f), F(alcCloseDevice, al_noop), F(alcDestroyContext, al_noop),
    F(AudioFileOpenURL, af_open), F(AudioFileClose, af_close), F(AudioFileOpenWithCallbacks, af_openWithCallbacks), F(AudioFileGetProperty, af_getProperty),
    F(AudioFileReadPackets, af_readPackets), F(AudioFileReadBytes, af_readBytes),
    F(ExtAudioFileOpenURL, ext_open), F(ExtAudioFileDispose, ext_dispose),
    F(ExtAudioFileGetProperty, ext_getProperty), F(ExtAudioFileSetProperty, ext_setProperty),
    F(ExtAudioFileRead, ext_read),
    F(AudioQueueNewOutput, aq_newOutput), F(AudioQueueAllocateBuffer, aq_allocateBuffer),
    F(AudioQueueFreeBuffer, aq_freeBuffer), F(AudioQueueEnqueueBuffer, aq_enqueueSimple),
    F(AudioQueueEnqueueBufferWithParameters, aq_enqueue), F(AudioQueueStart, aq_start), F(AudioQueueStop, aq_stop),
    F(AudioQueueReset, aq_reset), F(AudioQueueDispose, aq_dispose), F(AudioQueueAddPropertyListener, aq_addListener),
    F(AudioQueueSetProperty, aq_setProperty), F(AudioQueueGetProperty, aq_getProperty),
    F(AudioQueueSetParameter, aq_setParameter), F(AudioQueuePrime, aq_ok),
    F(AudioQueueAllocateBufferWithPacketDescriptions, aq_allocateBufferWithPacketDescriptions),
    F(AudioQueueGetCurrentTime, aq_getCurrentTime), F(AudioQueueCreateTimeline, aq_createTimeline),
    F(AudioQueueDisposeTimeline, aq_ok), F(AudioQueueFlush, aq_ok), F(AudioQueuePause, aq_pause),
    F(AudioQueueGetParameter, aq_getParameter), F(AudioQueueRemovePropertyListener, aq_removeListener),
    F(AudioFileGetPropertyInfo, af_getPropertyInfo), F(AudioServicesPlaySystemSound, aq_ok),
};
const int audio_imports_count = sizeof(audio_imports) / sizeof(audio_imports[0]);
