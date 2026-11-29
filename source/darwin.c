/**
 * @file darwin.c
 * @brief iOS Darwin libc, libgcc, and pthread emulation layer over Vita newlib.
 * @details Implements ARMv6 softfp Darwin system calls, POSIX threads with SceUID safety,
 *          virtual filesystem path translation to ux0:data/, high-resolution timers,
 *          and mathematical builtins.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/cpu.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "cpu.h"
#include "darwin_printf.h"
#include "hle.h"
#include "imports.h"
#include "log.h"
void file_cache_invalidate(void); // foundation.c
#include "macho.h"

// ---------------------------------------------------------------- paths

// Paths created by the game (NSHomeDirectory, bundle) are redirected to DATA_PATH.
const char *darwin_path(const char *in, char *out, size_t outlen) {
    if (!strncmp(in, "ux0:", 4) || !strncmp(in, "ur0:", 4) || !strncmp(in, "app0:", 5)) {
        snprintf(out, outlen, "%s", in);
        return out;
    }
    while (*in == '/')
        in++;
    snprintf(out, outlen, DATA_PATH "%s", in);
    return out;
}

// Read-only files are virtualised: iOS games keep hundreds of FILEs open (NBA Elite 11 opens its .sca archives
// once per asset and never closes them: 220+ at once while loading a match). The console caps open files, so
// fopen started failing and the game crashed on a NULL model; Vita3K has no cap. The game gets a vfile; at most
// VF_REAL of them hold a real FILE (least recently used one closed, reopened at the saved position on use).
#define VF_MAGIC 0x7646696Cu
#define VF_DEAD 0x76446561u // closed: kept in a pool like Darwin's FILEs (games fclose twice, e.g. NBA JAM's
                            // BGFileStream::close() + destructor); freeing it sent newlib's fclose to garbage
#define VF_REAL 24
typedef struct vfile {
    uint32_t magic;
    char path[256], mode[8];
    long pos;
    FILE *f;
    int eof, err;
    uint32_t stamp;
    const uint8_t *mem; // memory-backed (from a .pak or the small-file cache): no real FILE
    uint32_t mem_len;
    uint8_t *mem_owned; // private copy freed at fclose (big files)
} vfile;
static vfile *vf_open_list[VF_REAL];
static uint32_t vf_clock;
static vfile *vf_free_list[64];
static int vf_free_count;
static int is_vf(void *p) { return p && ((vfile *)p)->magic == VF_MAGIC; }
static int is_dead_vf(void *p) { return p && ((vfile *)p)->magic == VF_DEAD; }
static void vf_park(vfile *v) { // close the real file, keep the position
    if (!v->f)
        return;
    v->pos = ftell(v->f);
    fclose(v->f);
    v->f = NULL;
    for (int i = 0; i < VF_REAL; i++)
        if (vf_open_list[i] == v)
            vf_open_list[i] = NULL;
}
static FILE *vf_get(vfile *v) {
    int first = !v->stamp;
    v->stamp = ++vf_clock;
    if (v->f)
        return v->f;
    int slot = -1;
    for (int i = 0; i < VF_REAL && slot < 0; i++)
        if (!vf_open_list[i])
            slot = i;
    if (slot < 0) { // evict the least recently used
        slot = 0;
        for (int i = 1; i < VF_REAL; i++)
            if (vf_open_list[i]->stamp < vf_open_list[slot]->stamp)
                slot = i;
        vf_park(vf_open_list[slot]);
    }
    v->f = fopen(v->path, v->mode);
    if (!first) {
        static unsigned reopens;
        if (++reopens % 500 == 0)
            l_info("vfile: %u reopens", reopens);
    }
    if (!v->f) {
        if (!first) // not the first open (a missing file is normal there)
            l_warn("vfile: reopening %s failed (errno %d)", v->path, errno);
        v->err = 1;
        return NULL;
    }
    setvbuf(v->f, NULL, _IOFBF, 64 * 1024); // newlib's default buffer is 1 KB: one card read per KB otherwise
    fseek(v->f, v->pos, SEEK_SET);
    vf_open_list[slot] = v;
    return v->f;
}

// ---- memory-backed read-only files
// A directory with thousands of files is slow on the Vita: every open / stat scans it (NBA JAM's res/audio, 4404
// sounds: 100-440 ms per fopen - a micro-pause at each ball bounce, whistle or commentary line). Two remedies:
//  - <dir>.pak next to the directory (tools/pack_dir.py, made by prepare_from_ipa.py for big directories): one
//    archive, index in RAM; files are served from it without touching the directory;
//  - small files (<= MEMFILE_SMALL) are kept in an LRU RAM cache after their first read, from the .pak or not.
#define MEMFILE_SMALL (512 * 1024)
#define MEMFILE_TOTAL (24 * 1024 * 1024)
#define PAK_DIRS 8
// Files of a .pak loaded in the background at start (pak_prefetch) and kept for good: sound effects and music were
// read from the card on the main thread the first time they played (5-15 ms each, 150-230 ms for a music loop: a
// visible hitch in matches). Names starting with pak_prefetch_skip (patch.c; NBA JAM: the 4220 commentary lines)
// are left to the LRU cache.
#define PAK_PIN_TOTAL (24 * 1024 * 1024)
#define MF_SLOTS 1024
const char *pak_prefetch_skip;
static void pak_prefetch_start(int pi);
typedef struct {
    uint32_t hash, off, size;
} pak_ent;
static struct {
    char dir[256]; // with trailing '/'
    int fd;        // -1: no .pak for this directory
    pak_ent *ents;
    uint32_t n;
} paks[PAK_DIRS];
static int npaks;
static pthread_mutex_t pak_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t pk_hash(const char *s) {
    uint32_t h = 2166136261u;
    while (*s)
        h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}
static int pk_cmp(const void *a, const void *b) {
    uint32_t x = ((const pak_ent *)a)->hash, y = ((const pak_ent *)b)->hash;
    return x < y ? -1 : x > y;
}
// .pak: "NJPK", u32 count, count x {u32 name hash (FNV-1a of the file name), u32 offset, u32 size}, data
static int pak_for_dir(const char *dir) {
    for (int i = 0; i < npaks; i++)
        if (!strcmp(paks[i].dir, dir))
            return i;
    if (npaks >= PAK_DIRS)
        return -1;
    int i = npaks++;
    snprintf(paks[i].dir, sizeof(paks[i].dir), "%s", dir);
    paks[i].fd = -1;
    char pp[300];
    snprintf(pp, sizeof(pp), "%.*s.pak", (int)strlen(dir) - 1, dir);
    int fd = open(pp, O_RDONLY);
    if (fd < 0)
        return i;
    uint32_t hdr[2];
    if (read(fd, hdr, 8) != 8 || hdr[0] != 0x4B504A4E /* NJPK */) {
        close(fd);
        return i;
    }
    paks[i].ents = malloc(hdr[1] * sizeof(pak_ent));
    if (!paks[i].ents || read(fd, paks[i].ents, hdr[1] * sizeof(pak_ent)) != (int)(hdr[1] * sizeof(pak_ent))) {
        close(fd);
        return i;
    }
    qsort(paks[i].ents, hdr[1], sizeof(pak_ent), pk_cmp);
    paks[i].n = hdr[1], paks[i].fd = fd;
    l_info("files: %s served from %s (%u files)", dir, pp, (unsigned)hdr[1]);
    pak_prefetch_start(i);
    return i;
}
static struct mf {
    char *path;
    uint8_t *data;
    uint32_t len, stamp;
    int pinned; // prefetched: never evicted, not counted in MEMFILE_TOTAL
} mfs[MF_SLOTS];
static uint32_t mf_total, mf_clock, mf_pinned_total;
static struct mf *mf_find(const char *p) {
    for (int i = 0; i < MF_SLOTS; i++)
        if (mfs[i].path && !strcmp(mfs[i].path, p)) {
            mfs[i].stamp = ++mf_clock;
            return &mfs[i];
        }
    return NULL;
}
static void mf_add(const char *p, uint8_t *data, uint32_t len) {
    struct mf *slot = NULL;
    while (mf_total + len > MEMFILE_TOTAL || !slot) {
        struct mf *lru = NULL;
        slot = NULL;
        for (int i = 0; i < MF_SLOTS; i++) {
            if (!mfs[i].path) {
                slot = &mfs[i];
                continue;
            }
            if (mfs[i].pinned)
                continue;
            if (!lru || mfs[i].stamp < lru->stamp)
                lru = &mfs[i];
        }
        if (slot && mf_total + len <= MEMFILE_TOTAL)
            break;
        if (!lru)
            break;
        mf_total -= lru->len; // evict (vfiles still reading it hold a pointer: keep the data, leak it)
        free(lru->path);
        lru->path = NULL;
        slot = lru;
    }
    if (!slot)
        return;
    slot->path = strdup(p), slot->data = data, slot->len = len, slot->stamp = ++mf_clock, slot->pinned = 0;
    mf_total += len;
}
// caller holds pak_mtx; 0 = no free slot (data not taken)
static int mf_add_pinned(const char *p, uint8_t *data, uint32_t len) {
    for (int i = 0; i < MF_SLOTS; i++)
        if (!mfs[i].path) {
            mfs[i].path = strdup(p), mfs[i].data = data, mfs[i].len = len, mfs[i].stamp = ++mf_clock;
            mfs[i].pinned = 1;
            mf_pinned_total += len;
            return 1;
        }
    return 0;
}
// 1 = memory-backed contents for a read-only fopen (shared cache, or *owned private copy);
// -1 = the directory has a .pak without that file: it does not exist (no slow directory scan);
// 0 = not served from memory: real file
static int memfile_get(const char *p, const uint8_t **mem, uint32_t *len, uint8_t **owned) {
    const char *slash = strrchr(p, '/');
    if (!slash || strncmp(p, BUNDLE_PATH, strlen(BUNDLE_PATH)))
        return 0;
    pthread_mutex_lock(&pak_mtx);
    struct mf *c = mf_find(p);
    if (c) {
        *mem = c->data, *len = c->len, *owned = NULL;
        pthread_mutex_unlock(&pak_mtx);
        return 1;
    }
    char dir[256];
    snprintf(dir, sizeof(dir), "%.*s", (int)(slash - p + 1), p);
    int pi = pak_for_dir(dir);
    if (pi < 0 || paks[pi].fd < 0) {
        pthread_mutex_unlock(&pak_mtx);
        return 0; // no .pak: real file (cached after its first read, see memfile_store)
    }
    pak_ent key = {pk_hash(slash + 1), 0, 0};
    pak_ent *e = bsearch(&key, paks[pi].ents, paks[pi].n, sizeof(pak_ent), pk_cmp);
    if (!e) {
        pthread_mutex_unlock(&pak_mtx);
        // the .pak was built from this directory: a name it lacks is missing (a miss in res/audio scanned its
        // 4404 entries: 1.2 s during NBA JAM's match loading)
        return -1;
    }
    uint8_t *d = malloc(e->size ? e->size : 1);
    lseek(paks[pi].fd, e->off, SEEK_SET);
    int r = d ? read(paks[pi].fd, d, e->size) : -1;
    if (r != (int)e->size) {
        free(d);
        pthread_mutex_unlock(&pak_mtx);
        return 0;
    }
    *mem = d, *len = e->size;
    if (e->size <= MEMFILE_SMALL)
        mf_add(p, d, e->size), *owned = NULL;
    else
        *owned = d;
    pthread_mutex_unlock(&pak_mtx);
    return 1;
}
// Background prefetch of a .pak (see PAK_PIN_TOTAL). The index holds name hashes only: names come from the loose
// directory (listed once, here, off the main thread). Own descriptor, reads outside pak_mtx: fopen never waits
// for the card because of it.
static void *pak_prefetch_thread(void *arg) {
    int pi = (int)(intptr_t)arg;
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), cpu_light_mask());
    char dir[256], pp[300];
    pthread_mutex_lock(&pak_mtx);
    snprintf(dir, sizeof(dir), "%s", paks[pi].dir);
    pthread_mutex_unlock(&pak_mtx);
    snprintf(pp, sizeof(pp), "%.*s.pak", (int)strlen(dir) - 1, dir);
    uint64_t t0 = sceKernelGetProcessTimeWide();
    int fd = open(pp, O_RDONLY);
    DIR *d = opendir(dir);
    if (fd < 0 || !d) {
        l_info("files: no prefetch for %s (%s missing)", pp, fd < 0 ? "pak" : "directory");
        if (fd >= 0)
            close(fd);
        if (d)
            closedir(d);
        return NULL;
    }
    unsigned n = 0, bytes = 0, skipped = 0;
    size_t skip_len = pak_prefetch_skip ? strlen(pak_prefetch_skip) : 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.' || (skip_len && !strncmp(de->d_name, pak_prefetch_skip, skip_len)))
            continue;
        pak_ent key = {pk_hash(de->d_name), 0, 0};
        char p[512];
        snprintf(p, sizeof(p), "%s%s", dir, de->d_name);
        pthread_mutex_lock(&pak_mtx);
        pak_ent *e = bsearch(&key, paks[pi].ents, paks[pi].n, sizeof(pak_ent), pk_cmp);
        pak_ent ent = e ? *e : key;
        int have = !e || mf_find(p) != NULL;
        pthread_mutex_unlock(&pak_mtx);
        if (have)
            continue;
        if (bytes + ent.size > PAK_PIN_TOTAL) {
            skipped++;
            continue;
        }
        uint8_t *data = malloc(ent.size ? ent.size : 1);
        if (!data)
            break;
        if (lseek(fd, ent.off, SEEK_SET) < 0 || read(fd, data, ent.size) != (int)ent.size) {
            free(data);
            continue;
        }
        pthread_mutex_lock(&pak_mtx);
        int ok = !mf_find(p) && mf_add_pinned(p, data, ent.size);
        pthread_mutex_unlock(&pak_mtx);
        if (!ok)
            free(data);
        else
            n++, bytes += ent.size;
    }
    closedir(d);
    close(fd);
    l_info("files: prefetched %u files (%u KB) of %s in %u ms%s", n, bytes / 1024, pp,
           (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000), skipped ? " (cap reached, some left)" : "");
    return NULL;
}
static void pak_prefetch_start(int pi) {
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    if (pthread_create(&t, &attr, pak_prefetch_thread, (void *)(intptr_t)pi) == 0)
        pthread_detach(t);
    pthread_attr_destroy(&attr);
}

// a small loose file just opened for reading: keep a copy for the next opens
static void memfile_store(const char *p, FILE *f) {
    if (strncmp(p, BUNDLE_PATH, strlen(BUNDLE_PATH)))
        return;
    long cur = ftell(f);
    if (fseek(f, 0, SEEK_END) != 0)
        return;
    long n = ftell(f);
    if (n > 0 && n <= MEMFILE_SMALL) {
        uint8_t *d = malloc(n);
        fseek(f, 0, SEEK_SET);
        if (d && (long)fread(d, 1, n, f) == n) {
            pthread_mutex_lock(&pak_mtx);
            if (!mf_find(p))
                mf_add(p, d, n);
            else
                free(d);
            pthread_mutex_unlock(&pak_mtx);
        } else
            free(d);
    }
    fseek(f, cur, SEEK_SET);
}

static FILE *d_fopen(const char *path, const char *mode) {
    char p[512];
    darwin_path(path, p, sizeof(p));
    extern int loader_file_exists(const char *p);
    extern void file_cache_mark(const char *p, int exists);
    if (mode[0] == 'r' && !strchr(mode, '+') && strlen(p) < sizeof(((vfile *)0)->path)) {
        const uint8_t *mem;
        uint32_t mlen;
        uint8_t *owned = NULL;
        int got = memfile_get(p, &mem, &mlen, &owned);
        if (got < 0) {
            errno = ENOENT;
            return NULL;
        }
        if (got) { // .pak entry or cached small file: no card access
            vfile *v = vf_free_count ? vf_free_list[--vf_free_count] : malloc(sizeof(*v));
            memset(v, 0, sizeof(*v));
            v->magic = VF_MAGIC;
            snprintf(v->path, sizeof(v->path), "%s", p);
            snprintf(v->mode, sizeof(v->mode), "%s", mode);
            v->mem = mem, v->mem_len = mlen, v->mem_owned = owned, v->stamp = 1;
            return (FILE *)v;
        }
    }
    if (mode[0] == 'r' && !loader_file_exists(p)) { // cached: a missing file costs a card access otherwise
        l_debug("fopen(%s, %s) -> NULL (cached)", p, mode);
        errno = ENOENT;
        return NULL;
    }
    if (mode[0] == 'r' && !strchr(mode, '+') && strlen(p) < sizeof(((vfile *)0)->path)) {
        vfile *v = vf_free_count ? vf_free_list[--vf_free_count] : malloc(sizeof(*v));
        memset(v, 0, sizeof(*v));
        v->magic = VF_MAGIC;
        snprintf(v->path, sizeof(v->path), "%s", p);
        snprintf(v->mode, sizeof(v->mode), "%s", mode);
        if (!vf_get(v)) { // doesn't exist
            v->magic = 0;
            free(v);
            l_debug("fopen(%s, %s) -> NULL", p, mode);
            return NULL;
        }
        memfile_store(p, v->f);
        l_debug("fopen(%s, %s) -> vfile %p", p, mode, v);
        return (FILE *)v;
    }
    FILE *f = fopen(p, mode);
    if (f && (mode[0] != 'r' || strchr(mode, '+')))
        file_cache_mark(p, 1); // created / written: exists now
    l_debug("fopen(%s, %s) -> %p", p, mode, f);
    if (!f && mode[0] == 'r') {
        static int n;
        if (n++ < 40)
            l_warn("fopen(%s, %s) failed: errno %d", p, mode, errno);
    }
    return f;
}
static int d_fclose(FILE *f) {
    if (is_vf(f)) {
        vfile *v = (vfile *)f;
        if (v->mem_owned)
            free(v->mem_owned);
        v->mem = v->mem_owned = NULL;
        vf_park(v);
        v->magic = VF_DEAD;
        if (vf_free_count < (int)(sizeof(vf_free_list) / sizeof(vf_free_list[0])))
            vf_free_list[vf_free_count++] = v;
        // else: leaked on purpose, a later second fclose must still find VF_DEAD
        return 0;
    }
    if (is_dead_vf(f)) {
        errno = EBADF;
        return EOF;
    }
    return fclose(f);
}
static size_t d_fread(void *buf, size_t sz, size_t n, FILE *f) {
    if (is_dead_vf(f))
        return 0;
    if (!is_vf(f))
        return fread(buf, sz, n, f);
    vfile *v = (vfile *)f;
    if (v->mem) {
        if (!sz || !n)
            return 0;
        uint32_t left = v->pos < (long)v->mem_len ? v->mem_len - v->pos : 0;
        size_t items = left / sz < n ? left / sz : n;
        memcpy(buf, v->mem + v->pos, items * sz);
        v->pos += items * sz;
        if (items < n)
            v->eof = 1;
        return items;
    }
    FILE *r = vf_get(v);
    if (!r)
        return 0;
    size_t got = fread(buf, sz, n, r);
    if (got < n) {
        v->eof = feof(r) != 0;
        v->err = ferror(r) != 0;
    }
    return got;
}
static size_t d_fwrite(const void *buf, size_t sz, size_t n, FILE *f) {
    if (is_dead_vf(f))
        return 0;
    if (!is_vf(f))
        return fwrite(buf, sz, n, f);
    FILE *r = vf_get((vfile *)f);
    return r ? fwrite(buf, sz, n, r) : 0;
}
static int d_fseek(FILE *f, long off, int whence) {
    if (is_dead_vf(f))
        return -1;
    if (!is_vf(f))
        return fseek(f, off, whence);
    vfile *v = (vfile *)f;
    if (v->mem) {
        long np = whence == SEEK_SET ? off : whence == SEEK_CUR ? v->pos + off : (long)v->mem_len + off;
        if (np < 0)
            return -1;
        v->pos = np, v->eof = 0;
        return 0;
    }
    FILE *r = vf_get(v);
    if (!r)
        return -1;
    v->eof = 0;
    return fseek(r, off, whence);
}
static long d_ftell(FILE *f) {
    if (is_dead_vf(f))
        return -1;
    if (!is_vf(f))
        return ftell(f);
    vfile *v = (vfile *)f;
    return v->f ? ftell(v->f) : v->pos;
}
static int d_feof(FILE *f) { return is_vf(f) ? ((vfile *)f)->eof : is_dead_vf(f) ? 1 : feof(f); }
static int d_ferror(FILE *f) { return is_vf(f) ? ((vfile *)f)->err : is_dead_vf(f) ? 1 : ferror(f); }
static int d_fflush(FILE *f) {
    if (is_vf(f) || is_dead_vf(f))
        return 0;
    return fflush(f);
}
static int d_fputs(const char *str, FILE *f) {
    if (is_vf(f) || is_dead_vf(f))
        return EOF;
    return fputs(str, f);
}

static int d_mkdir(const char *path, int mode) {
    char p[512];
    file_cache_invalidate();
    return mkdir(darwin_path(path, p, sizeof(p)), mode);
}

// ---------------------------------------------------------------- stdio / errno / _chk

int d_free_check(void *p);
static FILE *d_stderrp, *d_stdinp;
static int d_close(int fd) {
    extern int fdbuf_close(int fd);
    if (fdbuf_close(fd))
        return 0; // read-only descriptor parked for the next open of the same file (darwin_ext.inc)
    return close(fd);
}

// Guest malloc returns zeroed memory: on iOS most blocks come from fresh zero pages, and game code that forgets to
// initialise a field works there by luck (NBA JAM's in-game render queue called through a garbage pointer).
#define IOS_ROUND(n) ((((n) ? (n) : 1) + 15) & ~(size_t)15)
// Guest heap bookkeeping: every guest malloc/calloc/realloc/new block is recorded (caller, size); free marks it.
// iOS's malloc detected double frees, printed a warning and went on - NBA JAM double-frees (smart pointer refcount
// blocks and buffers at match start) and newlib's free corrupted the heap. A second free of a recorded block is now
// ignored, like on iOS.
#define OWN_N (1 << 19)
static struct own_ent {
    uint32_t p, lr, n, freed;
} *own_tab;
// spinlock (every guest malloc / free / new / delete takes it: a pthread mutex cost ~1 us each, hundreds per frame)
static volatile int own_mtx;
static inline void own_lock(void) {
    int spins = 0;
    while (__sync_lock_test_and_set(&own_mtx, 1))
        while (own_mtx)
            if (++spins > 200) { // holder may be a lower-priority thread on this core: let it run
                sceKernelDelayThread(10);
                spins = 0;
            }
}
static inline void own_unlock(void) { __sync_lock_release(&own_mtx); }
static struct own_ent *own_slot(uint32_t p, int create) {
    uint32_t h = (p >> 3) & (OWN_N - 1), reuse = 0xFFFFFFFFu;
    for (int k = 0; k < 64; k++, h = (h + 1) & (OWN_N - 1)) {
        if (own_tab[h].p == p)
            return &own_tab[h];
        if (!own_tab[h].p) {
            if (!create)
                return NULL;
            return reuse != 0xFFFFFFFFu ? &own_tab[reuse] : &own_tab[h];
        }
        if (own_tab[h].freed && reuse == 0xFFFFFFFFu)
            reuse = h;
    }
    return create && reuse != 0xFFFFFFFFu ? &own_tab[reuse] : NULL;
}
// Owner tracking is off by default (it cost a lock and a cache miss in an 8 MB table on each of the ~5000 guest
// allocations per frame in NBA JAM); double frees are now caught from newlib's own chunk header (chunk_in_use).
// Set own_tracking = 1 (e.g. from a patch) for own_report() leak hunting.
int own_tracking;
void own_record(void *p, uint32_t lr, uint32_t n) {
    if (!p || !own_tracking)
        return;
    own_lock();
    if (!own_tab)
        own_tab = calloc(OWN_N, sizeof(*own_tab));
    struct own_ent *o = own_tab ? own_slot((uint32_t)p, 1) : NULL;
    if (o)
        o->p = (uint32_t)p, o->lr = lr, o->n = n, o->freed = 0;
    own_unlock();
}
// newlib (dlmalloc 2.6, no fastbins): a block is in use while the next chunk's PREV_INUSE bit is set; free clears it
static int chunk_in_use(void *p) {
    uint32_t size = ((uint32_t *)p)[-1] & ~3u;
    uint32_t *next_size = (uint32_t *)((uint8_t *)p - 8 + size) + 1;
    return *next_size & 1;
}
static struct own_ent *own_find(uint32_t p) { return own_tab ? own_slot(p, 0) : NULL; }
// Debugging leaks: live guest blocks grouped by allocating caller, biggest first.
void own_report(void) {
    enum { N = 512 };
    static struct { uint32_t lr, bytes, count; } agg[N];
    int n = 0;
    memset(agg, 0, sizeof(agg));
    own_lock();
    for (uint32_t i = 0; own_tab && i < OWN_N; i++) {
        struct own_ent *o = &own_tab[i];
        if (!o->p || o->freed)
            continue;
        int k;
        for (k = 0; k < n && agg[k].lr != o->lr; k++)
            ;
        if (k == n && n < N)
            agg[n++].lr = o->lr;
        if (k < N)
            agg[k].bytes += o->n, agg[k].count++;
    }
    own_unlock();
    for (int t = 0; t < 10; t++) {
        int best = -1;
        for (int k = 0; k < n; k++)
            if (agg[k].bytes && (best < 0 || agg[k].bytes > agg[best].bytes))
                best = k;
        if (best < 0)
            break;
        l_info("  live: %u KB in %u blocks from 0x%X", agg[best].bytes / 1024, agg[best].count,
               (unsigned)(agg[best].lr - MACHO_SLIDE));
        agg[best].bytes = 0;
    }
}
// 1 = free it, 0 = already freed (ignore)
static int own_release(void *p, uint32_t caller) {
    int ok = 1;
    own_lock();
    struct own_ent *o = own_find((uint32_t)p);
    if (o) {
        if (o->freed) {
            static int n;
            if (n++ < 20)
                l_warn("double free of %p (%u bytes, allocated from guest 0x%X) from 0x%X: ignored, as on iOS", p, o->n,
                       o->lr - MACHO_SLIDE, caller - MACHO_SLIDE);
            ok = 0;
        } else
            o->freed = 1;
    }
    own_unlock();
    return ok;
}
void guest_free(void *p) {
    if (!d_free_check(p))
        return;
    if (!chunk_in_use(p)) { // second free of the block: ignored, as iOS's malloc did (warning)
        static int n;
        if (n++ < 20)
            l_warn("double free of %p from 0x%X: ignored, as on iOS", p,
                   (unsigned)((uintptr_t)__builtin_return_address(0) - MACHO_SLIDE));
        return;
    }
    if (own_tracking && !own_release(p, (uint32_t)__builtin_return_address(0)))
        return;
    free(p);
}
static void *d_calloc_rec(size_t n, size_t sz) {
    void *p = calloc(1, IOS_ROUND((n ? n : 1) * (sz ? sz : 1)));
    own_record(p, (uint32_t)__builtin_return_address(0), n * sz);
    return p;
}
static void *d_realloc_rec(void *old, size_t n) {
    if (old && !d_free_check(old))
        old = NULL;
    if (old && !chunk_in_use(old)) // realloc of a freed block: behave like malloc
        old = NULL;
    if (old && own_tracking) {
        own_lock();
        struct own_ent *o = own_find((uint32_t)old);
        if (o)
            o->freed = 1;
        own_unlock();
    }
    void *p = realloc(old, IOS_ROUND(n));
    own_record(p, (uint32_t)__builtin_return_address(0), n);
    return p;
}
extern char *__malloc_sbrk_base;
extern void *__malloc_av_[];
extern void __malloc_lock(struct _reent *), __malloc_unlock(struct _reent *);
int heap_check(const char *where) {
    static int reported;
    if (reported)
        return 0;
    __malloc_lock(_REENT);
    uint8_t *base = (uint8_t *)__malloc_sbrk_base, *top = (uint8_t *)__malloc_av_[2];
    int bad = 0;
    if (base && base != (uint8_t *)-1 && top > base) {
        uint8_t *p = (uint8_t *)(((uintptr_t)base + 7) & ~7u), *prev = NULL;
        while (p < top) {
            uint32_t sz = ((uint32_t *)p)[1] & ~3u;
            if (sz < 16 || (sz & 7) || p + sz > top) {
                struct own_ent *o = prev ? own_find((uint32_t)(prev + 8)) : NULL;
                l_error("HEAP corrupt (%s): chunk %p size word 0x%08X; previous chunk %p (%u bytes) from guest 0x%X req %u",
                        where, p, ((uint32_t *)p)[1], prev, prev ? ((uint32_t *)prev)[1] & ~3u : 0,
                        o ? o->lr - MACHO_SLIDE : 0, o ? o->n : 0);
                if (prev) {
                    uint32_t *w = (uint32_t *)(prev + 8);
                    uint32_t psz = (((uint32_t *)prev)[1] & ~3u) - 8;
                    l_error("  previous block tail: %08X %08X %08X %08X | next: %08X %08X %08X %08X",
                            w[psz / 4 - 4], w[psz / 4 - 3], w[psz / 4 - 2], w[psz / 4 - 1], ((uint32_t *)p)[0],
                            ((uint32_t *)p)[1], ((uint32_t *)p)[2], ((uint32_t *)p)[3]);
                }
                bad = 1;
                reported = 1;
                break;
            }
            prev = p;
            p += sz;
        }
    }
    __malloc_unlock(_REENT);
    return bad;
}
// iOS's malloc rounds every block up to 16 bytes (tiny quantum): malloc(4) gives 16 usable bytes. NBA JAM writes a
// few bytes past its requests (an RGBA colour into a 4-byte smart pointer refcount block, a float after a 76-byte
// buffer): harmless on iOS, but with newlib they hit the next chunk's header (heap corruption at match start).
static void *d_malloc_zero(size_t n) {
    void *p = calloc(1, IOS_ROUND(n));
    own_record(p, (uint32_t)__builtin_return_address(0), n);
    return p;
}

static int *d___error(void) { return &errno; }

static void *d___memcpy_chk(void *d, const void *s, size_t n, size_t dn) { return memcpy(d, s, n); }
static char *d___strcpy_chk(char *d, const char *s, size_t dn) { return strcpy(d, s); }

// ---------------------------------------------------------------- printf with Darwin ABI (darwin_printf.c)

static int d_sprintf(char *buf, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    words w = {&ap, NULL};
    int r = darwin_vformat(buf, INT_MAX, fmt, &w);
    va_end(ap);
    return r;
}
static int d___sprintf_chk(char *buf, int flag, size_t len, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    words w = {&ap, NULL};
    int r = darwin_vformat(buf, len, fmt, &w);
    va_end(ap);
    return r;
}
static int d_vsprintf(char *buf, const char *fmt, const uint32_t *ap) {
    words w = {NULL, ap};
    return darwin_vformat(buf, INT_MAX, fmt, &w);
}
static int d_vsnprintf(char *buf, size_t size, const char *fmt, const uint32_t *ap) {
    words w = {NULL, ap};
    return darwin_vformat(buf, size, fmt, &w);
}

// stdout of newlib is not set up on secondary threads (fp->_write == NULL): guest console output goes to the log.
static int d_vprintf(const char *fmt, const uint32_t *ap) {
    char buf[1024];
    words w = {NULL, ap};
    int r = darwin_vformat(buf, sizeof(buf), fmt, &w);
    size_t n = strlen(buf);
    while (n && buf[n - 1] == '\n')
        buf[--n] = 0;
    l_info("guest: %s", buf);
    return r;
}
static int d_puts(const char *str) {
    l_info("guest: %s", str ? str : "(null)");
    return 1;
}
static int d_putchar(int c) { return c; }

// free() with a sanity check: a pointer that is misaligned, outside the heap or whose chunk header is not
// plausible is reported (with the guest caller) and leaked instead of corrupting newlib's heap.
int d_free_check(void *p) {
    uintptr_t a = (uintptr_t)p;
    if (!p)
        return 0;
    uint32_t size = ((uint32_t *)p)[-1] & ~7u;
    if ((a & 7) || a < 0x81000000 || size < 8 || size > (256u << 20)) {
        static int reported;
        if (reported++ < 20)
            l_error("free: invalid pointer %p (chunk size 0x%08X) from 0x%08X", p, (unsigned)size,
                    (unsigned)((uintptr_t)__builtin_return_address(0) - MACHO_SLIDE));
        return 0;
    }
    return 1;
}
static void d_free(void *p) { guest_free(p); }

static void d___assert_rtn(const char *func, const char *file, int line, const char *expr) {
    // iOS abort()s on a failed assert: stop instead of continuing with corrupt state
    fatal_error("guest assertion failed: %s (%s:%d %s)", expr, file, line, func);
}

// NSLog(@"format", ...): format is a CFString (C string pointer at +8).
static void d_NSLog(void *cfstr, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, cfstr);
    words w = {&ap, NULL};
    darwin_vformat(buf, sizeof(buf), cfstr ? *(const char **)((uint8_t *)cfstr + 8) : "(nil)", &w);
    va_end(ap);
    l_info("NSLog: %s", buf);
}

static int qsort_guest_cmp;
static int qsort_tramp(const void *a, const void *b) {
    return (int)call_guest((void *)qsort_guest_cmp, (uint32_t)a, (uint32_t)b, 0, 0);
}
static void d_qsort(void *base, size_t n, size_t sz, int (*cmp)(const void *, const void *)) {
    int prev = qsort_guest_cmp; // nested qsort: restored upon return
    qsort_guest_cmp = (int)cmp;
    qsort(base, n, sz, qsort_tramp);
    qsort_guest_cmp = prev;
}

// ---------------------------------------------------------------- time / system

static uint64_t d_mach_absolute_time(void) { return sceKernelGetProcessTimeWide(); }

typedef struct { uint32_t numer, denom; } mach_timebase_info_t;
static int d_mach_timebase_info(mach_timebase_info_t *info) {
    info->numer = 1000; // mach_absolute_time is in microseconds
    info->denom = 1;
    return 0;
}

#include "gles.h"
static int d_usleep(unsigned us) {
    int g = gles_yield_begin();
    sceKernelDelayThread(us);
    gles_yield_end(g);
    return 0;
}

static int d_sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
    if (!strcmp(name, "hw.machine")) {
        const char *model = "iPhone2,1"; // iPhone 3GS: game selects capable GLES1 texture profile
        size_t len = strlen(model) + 1;
        if (oldp && *oldlenp >= len)
            memcpy(oldp, model, len);
        *oldlenp = len;
        return 0;
    }
    errno = ENOENT;
    return -1;
}

static void d_exit(int code) {
    l_info("guest invoked exit(%d)", code);
    sceKernelExitProcess(0);
}

// ---------------------------------------------------------------- networking (offline stub)

static int d_net_fail(void) {
    errno = ENETDOWN;
    return -1;
}
static void *d_gethostbyname(const char *n) { return NULL; }
static int d_select(int n, void *r, void *w, void *e, void *t) { return 0; }

// ---------------------------------------------------------------- pthreads

// Darwin: pthread_mutex_t = {long sig; char opaque[40]}. Vita mutex stored in opaque.
// Darwin PTHREAD_MUTEX_INITIALIZER signature: 0x32AAABA7 (lazy initialized on first use).
#define DARWIN_MUTEX_SIG_INIT 0x32AAABA7
#define ML_MUTEX_SIG 0x4D4C5458
#define ML_MUTEXATTR_SIG 0x4D4C5441
typedef struct { uint32_t sig; pthread_mutex_t m; } d_mutex;
typedef struct { uint32_t sig; int type; } d_mutexattr;

static int d_pthread_mutexattr_init(d_mutexattr *a) {
    a->sig = ML_MUTEXATTR_SIG;
    a->type = 0;
    return 0;
}
static int d_pthread_mutexattr_destroy(d_mutexattr *a) {
    a->sig = 0;
    return 0;
}
static int d_pthread_mutexattr_settype(d_mutexattr *a, int type) {
    a->type = type; // Darwin: 0 normal, 1 errorcheck, 2 recursive
    return 0;
}
static int d_pthread_mutex_init(d_mutex *m, const d_mutexattr *a) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    if (a && a->sig == ML_MUTEXATTR_SIG)
        pthread_mutexattr_settype(&attr, a->type == 2 ? PTHREAD_MUTEX_RECURSIVE
                                         : a->type == 1 ? PTHREAD_MUTEX_ERRORCHECK : PTHREAD_MUTEX_NORMAL);
    int r = pthread_mutex_init(&m->m, &attr);
    pthread_mutexattr_destroy(&attr);
    m->sig = ML_MUTEX_SIG;
    return r;
}
static void mutex_lazy(d_mutex *m) {
    if (m->sig != ML_MUTEX_SIG) {
        if (m->sig != DARWIN_MUTEX_SIG_INIT)
            l_error("uninitialized mutex (sig 0x%08X) at %p", (unsigned)m->sig, m);
        d_pthread_mutex_init(m, NULL);
    }
}
static int d_pthread_mutex_lock(d_mutex *m) {
    mutex_lazy(m);
    if (pthread_mutex_trylock(&m->m) == 0)
        return 0;
    int g = gles_yield_begin(); // the holder may be waiting for GL
    int r = pthread_mutex_lock(&m->m);
    gles_yield_end(g);
    return r;
}
static int d_pthread_mutex_unlock(d_mutex *m) {
    mutex_lazy(m);
    return pthread_mutex_unlock(&m->m);
}
static int d_pthread_mutex_destroy(d_mutex *m) {
    if (m->sig != ML_MUTEX_SIG)
        return 0;
    m->sig = 0;
    return pthread_mutex_destroy(&m->m);
}

static int d_pthread_mutex_trylock(d_mutex *m) {
    mutex_lazy(m);
    return pthread_mutex_trylock(&m->m);
}

// Darwin: pthread_cond_t = {long sig; char opaque[24]}; PTHREAD_COND_INITIALIZER signature 0x3CB0B1BB.
#define DARWIN_COND_SIG_INIT 0x3CB0B1BB
#define ML_COND_SIG 0x4D4C434E
typedef struct { uint32_t sig; pthread_cond_t c; } d_cond;
static int d_pthread_cond_init(d_cond *c, const void *attr) {
    c->sig = ML_COND_SIG;
    return pthread_cond_init(&c->c, NULL);
}
static void cond_lazy(d_cond *c) {
    if (c->sig != ML_COND_SIG) {
        if (c->sig != DARWIN_COND_SIG_INIT && c->sig)
            l_warn("uninitialized condition (sig 0x%08X) at %p", (unsigned)c->sig, c);
        d_pthread_cond_init(c, NULL);
    }
}
static int d_pthread_cond_wait(d_cond *c, d_mutex *m) {
    cond_lazy(c);
    mutex_lazy(m);
    int g = gles_yield_begin();
    int r = pthread_cond_wait(&c->c, &m->m);
    gles_yield_end(g);
    return r;
}
typedef struct { int32_t tv_sec; int32_t tv_nsec; } d_timespec; // Darwin armv7: time_t and long are 32-bit
static int d_pthread_cond_timedwait(d_cond *c, d_mutex *m, const d_timespec *abs) {
    cond_lazy(c);
    mutex_lazy(m);
    struct timespec ts = {abs->tv_sec, abs->tv_nsec};
    int g = gles_yield_begin();
    int r = pthread_cond_timedwait(&c->c, &m->m, &ts);
    gles_yield_end(g);
    return r == ETIMEDOUT ? 60 /* Darwin ETIMEDOUT */ : r;
}
static int d_pthread_cond_signal(d_cond *c) {
    cond_lazy(c);
    return pthread_cond_signal(&c->c);
}
static int d_pthread_cond_broadcast(d_cond *c) {
    cond_lazy(c);
    return pthread_cond_broadcast(&c->c);
}
static int d_pthread_cond_destroy(d_cond *c) {
    if (c->sig != ML_COND_SIG)
        return 0;
    c->sig = 0;
    return pthread_cond_destroy(&c->c);
}
static int d_pthread_join(pthread_t t, void **ret) {
    int g = gles_yield_begin();
    int r = pthread_join(t, ret);
    gles_yield_end(g);
    return r;
}
static int d_pthread_key_create(uint32_t *key, void (*dtor)(void *)) {
    pthread_key_t k;
    int r = pthread_key_create(&k, NULL); // guest destructors are not run (threads rarely exit)
    *key = (uint32_t)k;
    return r;
}
static int d_pthread_key_delete(uint32_t key) { return pthread_key_delete((pthread_key_t)key); }
static void *d_pthread_getspecific(uint32_t key) { return pthread_getspecific((pthread_key_t)key); }
static int d_pthread_setspecific(uint32_t key, const void *v) { return pthread_setspecific((pthread_key_t)key, v); }

#define GUEST_THREAD_STACK (2 * 1024 * 1024)
typedef struct { void *fn, *arg; } guest_thread;
void cxx_thread_exit(void);
static void *thread_tramp(void *p) {
    guest_thread t = *(guest_thread *)p;
    free(p);
    // guest threads off the main thread's core (main.c)
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), cpu_bg_mask());
    uintptr_t *obj = t.arg, *field1 = obj && (uintptr_t)obj > 0x81000000 ? (uintptr_t *)obj[1] : NULL;
    l_info("guest thread 0x%08X: fn 0x%08X arg %p (vtable 0x%08X, field1 vtable 0x%08X)", sceKernelGetThreadId(),
           (unsigned)((uintptr_t)t.fn - MACHO_SLIDE), t.arg, obj && (uintptr_t)obj > 0x81000000 ? (unsigned)(obj[0] - MACHO_SLIDE) : 0,
           field1 && (uintptr_t)field1 > 0x81000000 ? (unsigned)(field1[0] - MACHO_SLIDE) : 0);
    uint32_t r = call_guest(t.fn, (uint32_t)t.arg, 0, 0, 0);
    cxx_thread_exit();
    gles_thread_exit();
    return (void *)r;
}
static int d_pthread_create(pthread_t *thr, const void *darwin_attr, void *fn, void *arg) {
    guest_thread *t = malloc(sizeof(*t));
    t->fn = fn;
    t->arg = arg;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    // iOS gives secondary threads 512 KB, but host calls (thunks, Darwin printf buffers, softfp glue) use more
    // stack than the iOS libraries did. NFS Shift 2's AppEngineThread overflowed 512 KB into the stack of the
    // next thread (stacks are contiguous), corrupting it while it slept: 2 MB per guest thread.
    pthread_attr_setstacksize(&attr, GUEST_THREAD_STACK);
    int r = pthread_create(thr, &attr, thread_tramp, t);
    pthread_attr_destroy(&attr);
    l_debug("pthread_create(0x%08X) -> %d", (unsigned)fn - MACHO_SLIDE, r);
    return r;
}
static int d_pthread_detach(pthread_t t) {
    if (!t)
        return 0;
    // If handle is a Sony Vita SceUID (0x4001xxxx)
    if (((uintptr_t)t & 0xFFFF0000) == 0x40010000) {
        l_info("pthread_detach(SceUID 0x%08X) -> ok", (unsigned)(uintptr_t)t);
        return 0;
    }
    // If handle is a pointer to pte_thread_t in user memory
    uintptr_t addr = (uintptr_t)t;
    if (addr >= 0x81000000 && addr < 0x90000000 && (addr & 3) == 0) {
        uint32_t first = *(uint32_t *)addr;
        if ((first & 0xFFFF0000) == 0x40010000) {
            return pthread_detach(t);
        }
    }
    l_info("pthread_detach(%p) safely ignored", (void *)t);
    return 0;
}

static pthread_t d_pthread_self(void) {
    pthread_t p = pthread_self();
    if (p)
        return p;
    return (pthread_t)sceKernelGetThreadId();
}

static int d_pthread_setschedparam(pthread_t t, int policy, const void *param) { return 0; }

// Named semaphores (FMOD): Darwin sem_t* -> Vita SceUID.
typedef struct { SceUID id; } d_sem;
static d_sem *d_sem_open(const char *name, int oflag, ...) {
    va_list ap;
    va_start(ap, oflag);
    va_arg(ap, int); // mode
    unsigned value = va_arg(ap, unsigned);
    va_end(ap);
    d_sem *s = malloc(sizeof(*s));
    s->id = sceKernelCreateSema("ml_sem", 0, value, 0x7FFFFFFF, NULL);
    if (s->id < 0) {
        free(s);
        return (d_sem *)-1; // SEM_FAILED
    }
    return s;
}
static int d_sem_close(d_sem *s) {
    if (!s || s == (d_sem *)-1)
        return -1;
    sceKernelDeleteSema(s->id);
    free(s);
    return 0;
}
static int d_sem_unlink(const char *name) { return 0; }
static int d_sem_wait(d_sem *s) {
    if (!s || s == (d_sem *)-1)
        return -1;
    if (sceKernelPollSema(s->id, 1) >= 0)
        return 0;
    int g = gles_yield_begin();
    int r = sceKernelWaitSema(s->id, 1, NULL) < 0 ? -1 : 0;
    gles_yield_end(g);
    return r;
}
static int d_sem_post(d_sem *s) {
    if (!s || s == (d_sem *)-1)
        return -1;
    return sceKernelSignalSema(s->id, 1) < 0 ? -1 : 0;
}

// ---------------------------------------------------------------- C++ / blocks / exceptions

static int d___cxa_atexit(void *f, void *a, void *d) { return 0; } // games never terminate cleanly
// Function-local statics (BGSingleton<T>::Instance...) must be constructed once even when two threads get there
// together (NBA JAM's loader thread and the main thread at match start): one recursive lock held from acquire to
// release/abort, like libsupc++ without per-guard waiting. A thread that has to wait gives up the GL token first.
static pthread_mutex_t guard_mtx;
static int guard_mtx_ready;
static void guard_init(void) {
    if (__sync_bool_compare_and_swap(&guard_mtx_ready, 0, 1)) {
        pthread_mutexattr_t a;
        pthread_mutexattr_init(&a);
        pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&guard_mtx, &a);
        pthread_mutexattr_destroy(&a);
        guard_mtx_ready = 2;
    }
    while (guard_mtx_ready != 2)
        sceKernelDelayThread(100);
}
static int d___cxa_guard_acquire(uint8_t *g) {
    if (*(volatile uint8_t *)g)
        return 0;
    guard_init();
    if (pthread_mutex_trylock(&guard_mtx) != 0) {
        int y = gles_yield_begin();
        pthread_mutex_lock(&guard_mtx);
        gles_yield_end(y);
    }
    if (*(volatile uint8_t *)g) {
        pthread_mutex_unlock(&guard_mtx);
        return 0;
    }
    return 1; // caller constructs, then release (or abort)
}
static void d___cxa_guard_release(uint8_t *g) {
    __sync_synchronize();
    *(volatile uint8_t *)g = 1;
    pthread_mutex_unlock(&guard_mtx);
}
static void d___cxa_guard_abort(uint8_t *g) { pthread_mutex_unlock(&guard_mtx); }
static void d___cxa_pure_virtual(void) { fatal_error("__cxa_pure_virtual"); }

static uint8_t d_NSConcreteStackBlock[32];
static void d_Block_object_assign(void **dst, void *src, int flags) { *dst = src; }
static void d_Block_object_dispose(void *obj, int flags) {}

static uint8_t d_dispatch_main_q[64];
static void *d_dispatch_get_global_queue(long prio, unsigned long flags) { return d_dispatch_main_q; }
static void d_dispatch_async(void *q, void *block) { l_debug("dispatch_async ignored"); }

// ---------------------------------------------------------------- libgcc softfp (Apple *vfp)

SOFTFP static float f_add(float a, float b) { return a + b; }
SOFTFP static float f_sub(float a, float b) { return a - b; }
SOFTFP static float f_mul(float a, float b) { return a * b; }
SOFTFP static float f_div(float a, float b) { return a / b; }
SOFTFP static double d_add(double a, double b) { return a + b; }
SOFTFP static double d_sub(double a, double b) { return a - b; }
SOFTFP static double d_mul(double a, double b) { return a * b; }
// compiler-rt *vfp comparisons: return 1 if condition is true (unlike libgcc -1/0/1).
SOFTFP static int f_eq(float a, float b) { return a == b; }
SOFTFP static int f_ne(float a, float b) { return !(a == b); }
SOFTFP static int f_gt(float a, float b) { return a > b; }
SOFTFP static int f_ge(float a, float b) { return a >= b; }
SOFTFP static int f_lt(float a, float b) { return a < b; }
SOFTFP static int f_le(float a, float b) { return a <= b; }
SOFTFP static int dd_gt(double a, double b) { return a > b; }
SOFTFP static int dd_ge(double a, double b) { return a >= b; }
SOFTFP static int dd_lt(double a, double b) { return a < b; }
SOFTFP static double f_ext(float a) { return a; }
SOFTFP static float d_trunc(double a) { return (float)a; }
SOFTFP static int f_toi(float a) { return (int)a; }
SOFTFP static int d_toi(double a) { return (int)a; }
SOFTFP static long long f_toll(float a) { return (long long)a; }
SOFTFP static long long d_toll(double a) { return (long long)a; }
SOFTFP static unsigned long long f_toull(float a) { return (unsigned long long)a; }
SOFTFP static float i_tof(int a) { return (float)a; }
SOFTFP static float u_tof(unsigned a) { return (float)a; }
SOFTFP static double i_tod(int a) { return (double)a; }
SOFTFP static double ll_tod(long long a) { return (double)a; }
SOFTFP static float ll_tof(long long a) { return (float)a; }

static int i_div(int a, int b) { return a / b; }
static int i_mod(int a, int b) { return a % b; }
static unsigned u_div(unsigned a, unsigned b) { return a / b; }
static unsigned u_mod(unsigned a, unsigned b) { return a % b; }
static long long ll_div(long long a, long long b) { return a / b; }
static long long ll_mod(long long a, long long b) { return a % b; }
static long long ll_mul(long long a, long long b) { return a * b; }
static unsigned long long ull_div(unsigned long long a, unsigned long long b) { return a / b; }
static unsigned long long ull_mod(unsigned long long a, unsigned long long b) { return a % b; }
static int ll_cmp(long long a, long long b) { return a < b ? 0 : a == b ? 1 : 2; }

SOFTFP static float m_acosf(float x) { return acosf(x); }
static void fast_sincosf(float x, float *s, float *c); // darwin_ext.inc (fast, ~1 ulp)
SOFTFP static float m_cosf(float x) {
    float s, c;
    fast_sincosf(x, &s, &c);
    return c;
}
SOFTFP static float m_sinf(float x) {
    float s, c;
    fast_sincosf(x, &s, &c);
    return s;
}
SOFTFP static float m_tanf(float x) { return tanf(x); }
SOFTFP static float m_expf(float x) { return expf(x); }
SOFTFP static float m_logf(float x) { return logf(x); }
SOFTFP static float m_log10f(float x) { return log10f(x); }
SOFTFP static float m_floorf(float x) { return floorf(x); }
SOFTFP static long m_lrintf(float x) { return lrintf(x); }
SOFTFP static double m_cos(double x) { return cos(x); }
SOFTFP static double m_sin(double x) { return sin(x); }
SOFTFP static double m_floor(double x) { return floor(x); }
SOFTFP static double m_log10(double x) { return log10(x); }
SOFTFP static double m_atan2(double y, double x) { return atan2(y, x); }
SOFTFP static double m_fmod(double x, double y) { return fmod(x, y); }
SOFTFP static double m_pow(double x, double y) { return pow(x, y); }
SOFTFP static double m_ldexp(double x, int e) { return ldexp(x, e); }

// ---------------------------------------------------------------- import table

// name without Mach-O prepended "_": F(__divsi3, ...) registers "___divsi3".
#define F(name, fn) {"_" #name, (uintptr_t)(fn)}
#define D(name) {"_" #name, (uintptr_t)(name)} // identical signature in newlib
#define V(name, ptr) {"_" #name, (uintptr_t)(ptr), 1} // data symbol, not function

extern volatile uint32_t prof_io_us, prof_io_n;
volatile uint32_t prof_io_main_us, prof_io_main_n;
// slow file operations (> 4 ms) are logged with what they did (first 400): finds what stalls a frame
void prof_io_note(uint64_t t0, const char *op, const char *path, long bytes) {
    extern int uikit_main_tid(void);
    uint32_t d = (uint32_t)(sceKernelGetProcessTimeWide() - t0);
    int main_t = sceKernelGetThreadId() == uikit_main_tid();
    prof_io_us += d, prof_io_n++;
    if (main_t)
        prof_io_main_us += d, prof_io_main_n++;
    static int logged;
    if (d > 4000 && logged < 400) {
        logged++;
        l_info("IO slow: %s %s %ld bytes %u ms (%s)", op, path ? path : "?", bytes, d / 1000, main_t ? "main" : "thread");
    }
}
void prof_io_add(uint64_t t0) { prof_io_note(t0, "io", NULL, 0); }
static void *p_fopen(const char *p, const char *m) {
    uint64_t t = sceKernelGetProcessTimeWide();
    int g = gles_yield_begin();
    void *r = d_fopen(p, m);
    gles_yield_end(g);
    prof_io_note(t, r ? "fopen" : "fopen-miss", p, 0);
    return r;
}
static size_t p_fread(void *buf, size_t sz, size_t n, FILE *f) {
    uint64_t t = sceKernelGetProcessTimeWide();
    int g = gles_yield_begin();
    size_t r = d_fread(buf, sz, n, f);
    gles_yield_end(g);
    prof_io_note(t, "fread", is_vf(f) ? ((vfile *)f)->path : NULL, (long)(r * sz));
    return r;
}
const import_entry darwin_imports[] = {
    // memory / strings
    F(malloc, d_malloc_zero), F(calloc, d_calloc_rec), F(realloc, d_realloc_rec), F(free, d_free), {"_memcpy", (uintptr_t)memcpy, 1}, {"_memmove", (uintptr_t)memmove, 1}, {"_memset", (uintptr_t)memset, 1},
    {"_memcmp", (uintptr_t)memcmp, 1},
    D(memchr), D(bzero), {"_strlen", (uintptr_t)strlen, 1}, D(strcmp), D(strcpy), D(strncpy), D(strstr), D(strtok),
    D(atoi), D(rand), D(srand), F(sprintf, d_sprintf), F(vsprintf, d_vsprintf),
    F(vsnprintf, d_vsnprintf), F(vprintf, d_vprintf), D(sscanf), F(puts, d_puts), F(putchar, d_putchar),
    F(qsort, d_qsort), F(_ZdlPv, d_free),
    F(__memcpy_chk, d___memcpy_chk), F(__strcpy_chk, d___strcpy_chk),
    F(__sprintf_chk, d___sprintf_chk), F(__assert_rtn, d___assert_rtn), F(__error, d___error),
    F(NSLog, d_NSLog),
    // stdio
    F(fopen, p_fopen), F(fclose, d_fclose), F(fread, p_fread), F(fwrite, d_fwrite), F(fseek, d_fseek),
    F(ftell, d_ftell), F(feof, d_feof), F(ferror, d_ferror), F(fflush, d_fflush), F(fputs, d_fputs), F(mkdir, d_mkdir), F(close, d_close), V(__stderrp, &d_stderrp),
    V(__stdinp, &d_stdinp),
    // time / system
    D(gettimeofday), F(usleep, d_usleep), F(mach_absolute_time, d_mach_absolute_time),
    F(mach_timebase_info, d_mach_timebase_info), F(sysctlbyname, d_sysctlbyname), F(exit, d_exit),
    // network: offline stubs
    F(socket, d_net_fail), F(connect, d_net_fail), F(bind, d_net_fail), F(listen, d_net_fail),
    F(accept, d_net_fail), F(send, d_net_fail), F(recv, d_net_fail), F(setsockopt, d_net_fail),
    F(fcntl, d_net_fail), F(inet_addr, d_net_fail), F(gethostbyname, d_gethostbyname),
    F(select, d_select),
    // pthreads / semaphores
    F(pthread_create, d_pthread_create), F(pthread_detach, d_pthread_detach), F(pthread_self, d_pthread_self),
    F(pthread_setschedparam, d_pthread_setschedparam), F(pthread_mutex_init, d_pthread_mutex_init),
    F(pthread_mutex_lock, d_pthread_mutex_lock), F(pthread_mutex_unlock, d_pthread_mutex_unlock),
    F(pthread_mutex_destroy, d_pthread_mutex_destroy), F(pthread_mutex_trylock, d_pthread_mutex_trylock),
    F(pthread_cond_init, d_pthread_cond_init), F(pthread_cond_wait, d_pthread_cond_wait),
    F(pthread_cond_timedwait, d_pthread_cond_timedwait), F(pthread_cond_signal, d_pthread_cond_signal),
    F(pthread_cond_broadcast, d_pthread_cond_broadcast), F(pthread_cond_destroy, d_pthread_cond_destroy),
    F(pthread_join, d_pthread_join), F(pthread_key_create, d_pthread_key_create),
    F(pthread_key_delete, d_pthread_key_delete), F(pthread_getspecific, d_pthread_getspecific),
    F(pthread_setspecific, d_pthread_setspecific), F(pthread_mutexattr_init, d_pthread_mutexattr_init),
    F(pthread_mutexattr_settype, d_pthread_mutexattr_settype), F(pthread_mutexattr_destroy, d_pthread_mutexattr_destroy), F(sem_open, d_sem_open),
    F(sem_close, d_sem_close), F(sem_unlink, d_sem_unlink), F(sem_wait, d_sem_wait),
    F(sem_post, d_sem_post),
    // C++ / blocks / exceptions / GCD
    F(__cxa_atexit, d___cxa_atexit), F(__cxa_guard_acquire, d___cxa_guard_acquire),
    F(__cxa_guard_release, d___cxa_guard_release), F(__cxa_guard_abort, d___cxa_guard_abort), F(__cxa_pure_virtual, d___cxa_pure_virtual),
    V(_NSConcreteStackBlock, d_NSConcreteStackBlock),
    F(_Block_object_assign, d_Block_object_assign), F(_Block_object_dispose, d_Block_object_dispose),
    V(_dispatch_main_q, d_dispatch_main_q), F(dispatch_get_global_queue, d_dispatch_get_global_queue),
    F(dispatch_async, d_dispatch_async),
    // softfp helpers
    F(__addsf3vfp, f_add), F(__subsf3vfp, f_sub), F(__mulsf3vfp, f_mul), F(__divsf3vfp, f_div),
    F(__adddf3vfp, d_add), F(__subdf3vfp, d_sub), F(__muldf3vfp, d_mul),
    F(__eqsf2vfp, f_eq), F(__nesf2vfp, f_ne), F(__gtsf2vfp, f_gt), F(__gesf2vfp, f_ge),
    F(__ltsf2vfp, f_lt), F(__lesf2vfp, f_le), F(__gtdf2vfp, dd_gt), F(__gedf2vfp, dd_ge),
    F(__ltdf2vfp, dd_lt), F(__extendsfdf2vfp, f_ext), F(__truncdfsf2vfp, d_trunc),
    F(__fixsfsivfp, f_toi), F(__fixdfsivfp, d_toi), F(__fixsfdi, f_toll), F(__fixdfdi, d_toll),
    F(__fixunssfdi, f_toull), F(__floatsisfvfp, i_tof), F(__floatunssisfvfp, u_tof),
    F(__floatsidfvfp, i_tod), F(__floatdidf, ll_tod), F(__floatdisf, ll_tof),
    F(__divsi3, i_div), F(__modsi3, i_mod), F(__udivsi3, u_div), F(__umodsi3, u_mod),
    F(__divdi3, ll_div), F(__moddi3, ll_mod), F(__muldi3, ll_mul), F(__udivdi3, ull_div),
    F(__umoddi3, ull_mod), F(__cmpdi2, ll_cmp),
    // math softfp
    F(acosf, m_acosf), F(cosf, m_cosf), F(sinf, m_sinf), F(tanf, m_tanf), F(expf, m_expf),
    F(logf, m_logf), F(log10f, m_log10f), F(floorf, m_floorf), F(lrintf, m_lrintf), F(cos, m_cos),
    F(sin, m_sin), F(floor, m_floor), F(log10, m_log10), F(atan2, m_atan2), F(fmod, m_fmod),
    F(pow, m_pow), F(ldexp, m_ldexp),
};
const int darwin_imports_count = sizeof(darwin_imports) / sizeof(darwin_imports[0]);

#include "darwin_ext.inc"

void darwin_init(void) {
    rune_init();
    d_stderrp = stderr;
    d_stdinp = stdin;
}
