// Darwin libc / libm / libstdc++ / ObjC runtime extensions, included at the end of darwin.c.
// Generic: stdio helpers (getc slow path, stat/fstat with the Darwin struct layout), more string and math
// functions (softfp), ctype (_DefaultRuneLocale), sysctl/uname, zlib, and the old libstdc++ ABI symbols
// (COW std::string, red-black tree, list) forwarded to VitaSDK's libstdc++, which still exports them.

#include <ctype.h>
#include <sys/stat.h>
#include <malloc.h>
#include <zlib.h>

#include "objc_rt.h"

// ---------------------------------------------------------------- stdio

// Darwin's getc() is the macro (--fp->_r < 0 ? __srget(fp) : *fp->_p++); newlib's FILE starts with the same
// {_p, _r, _w, _flags, _file} fields, so only the refill needs forwarding.
extern int __srget_r(struct _reent *, FILE *);
static int dx___srget(FILE *fp) { return __srget_r(_REENT, fp); }

// struct stat of iOS armv7: the 64-bit-inode layout (even for the plain _stat/_fstat symbols), and the iOS
// ARM ABI aligns 64-bit members to 4 bytes, so it is written by byte offset (108 bytes):
//   0 dev, 4 mode (u16), 6 nlink (u16), 8 ino (u64), 16 uid, 20 gid, 24 rdev, 28 atime {s, ns},
//   36 mtime, 44 ctime, 52 birthtime, 60 size (i64), 68 blocks (i64), 76 blksize, 80 flags, 84 gen.
// (NFS Shift 2 reads st_size at offset 60.)
#define DARWIN_STAT_SIZE 108
typedef uint8_t darwin_stat;
static void put32(uint8_t *b, int off, uint32_t v) { memcpy(b + off, &v, 4); }
static void put64(uint8_t *b, int off, uint64_t v) { memcpy(b + off, &v, 8); }
static void to_darwin_stat(const struct stat *s, darwin_stat *d) {
    memset(d, 0, DARWIN_STAT_SIZE);
    uint16_t mode = s->st_mode, nlink = 1;
    memcpy(d + 4, &mode, 2);
    memcpy(d + 6, &nlink, 2);
    put64(d, 8, 1);
    put32(d, 16, 501);
    put32(d, 20, 501);
    put32(d, 28, s->st_atime);
    put32(d, 36, s->st_mtime);
    put32(d, 44, s->st_ctime);
    put32(d, 52, s->st_ctime);
    put64(d, 60, s->st_size);
    put64(d, 68, (s->st_size + 511) / 512);
    put32(d, 76, 4096);
}
static int dx_stat(const char *path, darwin_stat *out) {
    char p[512];
    struct stat s;
    int r = stat(darwin_path(path, p, sizeof(p)), &s);
    if (r == 0)
        to_darwin_stat(&s, out);
    return r;
}
static int dx_fstat(int fd, darwin_stat *out) {
    struct stat s;
    int r = fstat(fd, &s);
    if (r == 0)
        to_darwin_stat(&s, out);
    return r;
}
static int dx_unlink(const char *path) {
    char p[512];
    file_cache_invalidate();
    return unlink(darwin_path(path, p, sizeof(p)));
}
static int dx_fail(void) {
    errno = ENOSYS;
    return -1;
}
static int dx_zero(void) { return 0; }
static void dx_void(void) {}
static void *dx_null(void) { return NULL; }


// ---------------------------------------------------------------- POSIX file descriptors / directories
// (PhysFS's unix platform layer, statically linked into NBA JAM, uses open/read/lseek and opendir/readdir.)

#include <dirent.h>
#include <fcntl.h>
#include <psp2/io/stat.h>

// Darwin <fcntl.h> flags -> newlib
#define DW_O_ACCMODE 0x0003
#define DW_O_NONBLOCK 0x0004
#define DW_O_APPEND 0x0008
#define DW_O_CREAT 0x0200
#define DW_O_TRUNC 0x0400
#define DW_O_EXCL 0x0800
extern volatile uint32_t prof_io_us, prof_io_n;
static int dx_open_impl(const char *path, int dflags, int mode);
static int dx_read_impl(int fd, void *buf, size_t n);
static pthread_mutex_t fdbuf_mtx;
static int park_take(const char *path);
static void cache_forget_path(const char *p);
void fdbuf_open_path(int fd, const char *path);
void fdbuf_open(int fd, int readonly);
// File I/O releases the GL token: a streaming / loader thread reading the memory card (several ms per read) held
// it and froze the main thread's frame (micro-pauses in matches).
void prof_io_add(uint64_t t0);
void prof_io_note(uint64_t t0, const char *op, const char *path, long bytes);
static const char *fdbuf_path(int fd);
static int dx_open(const char *path, int dflags, int mode) {
    uint64_t t = sceKernelGetProcessTimeWide();
    int g = gles_yield_begin();
    int r = dx_open_impl(path, dflags, mode);
    gles_yield_end(g);
    prof_io_note(t, r >= 0 ? "open" : "open-miss", path, 0);
    return r;
}
static int dx_read(int fd, void *buf, size_t n) {
    uint64_t t = sceKernelGetProcessTimeWide();
    int g = gles_yield_begin();
    int r = dx_read_impl(fd, buf, n);
    gles_yield_end(g);
    prof_io_note(t, "read", fdbuf_path(fd), r);
    return r;
}
static int dx_open_impl(const char *path, int dflags, int mode) {
    char p[512];
    int flags = dflags & DW_O_ACCMODE;
    if (dflags & DW_O_APPEND)
        flags |= O_APPEND;
    if (dflags & DW_O_CREAT)
        flags |= O_CREAT;
    if (dflags & DW_O_TRUNC)
        flags |= O_TRUNC;
    if (dflags & DW_O_EXCL)
        flags |= O_EXCL;
    darwin_path(path, p, sizeof(p));
    int ro = (flags & O_ACCMODE) == O_RDONLY && !(flags & (O_CREAT | O_TRUNC));
    extern int loader_file_exists(const char *p);
    extern void file_cache_mark(const char *p, int exists);
    if (ro && !loader_file_exists(p)) {
        errno = ENOENT;
        return -1;
    }
    int fd = -1;
    if (ro) {
        pthread_mutex_lock(&fdbuf_mtx);
        fd = park_take(p);
        pthread_mutex_unlock(&fdbuf_mtx);
    } else // written files must not be read from stale cached blocks / parked descriptors
        cache_forget_path(p);
    if (fd < 0)
        fd = open(p, flags, mode ? mode : 0666);
    l_debug("open(%s, 0x%x) -> %d", p, dflags, fd);
    if (fd >= 0 && !ro)
        file_cache_mark(p, 1); // created / written: exists now
    if (fd >= 0 && ro)
        fdbuf_open_path(fd, p);
    else if (fd >= 0)
        fdbuf_open(fd, 0);
    return fd;
}
// Read-only descriptors get a 64 KB read cache: PhysFS reads the res/ zip archives in small pieces (headers,
// directory entries), each one a separate sceIoRead/lseek on the memory card otherwise (slow match loading; the
// Android port fixed the same with buffered PSARC reads).
#define FDBUF_MAX 64
#define FDBUF_SIZE (64 * 1024)
// Read-only descriptors read through a global cache of 64 KB blocks keyed by (file, block), shared by every open of
// the same file, and closed read-only descriptors are kept open ("parked") for the next open of that path. The
// game looks resources up by reopening its res/ archives and re-reading their directory every time (27 card
// accesses, ~0.5 s, per texture / sound loaded during a match: the micro-pauses); with this they stay in RAM.
#define BLK_N 384           // 24 MB (the guest uses ~45 MB of the 144 MB heap)
#define PARK_MAX 12
#define FILE_IDS 256
static struct fdbuf {
    int fd, file;           // file id (index in file_paths)
    int64_t pos;            // logical position
    int used;
} fdbufs[FDBUF_MAX];
static char *file_paths[FILE_IDS];
// Small read-only files are kept whole in RAM (read once, sequentially, at their first open): the in-match
// animation archive res/game.anim (7.9 MB) was read in small scattered pieces, one card access each (5 ms) per
// new move - the worst micro-pauses. Up to WHOLE_MAX bytes per file, WHOLE_TOTAL in all.
#define WHOLE_MAX (12 * 1024 * 1024)
#define WHOLE_TOTAL (32 * 1024 * 1024)
static uint8_t *file_whole[FILE_IDS];
static uint32_t file_whole_len[FILE_IDS], whole_total;
static void whole_load(int fd, int id) {
    if (id < 0 || file_whole[id])
        return;
    off_t end = lseek(fd, 0, SEEK_END);
    if (end <= 0 || end > WHOLE_MAX || whole_total + end > WHOLE_TOTAL || end < 256 * 1024)
        return; // big archives: block cache; tiny files: not worth it
    uint8_t *m = malloc(end);
    if (!m)
        return;
    lseek(fd, 0, SEEK_SET);
    off_t got = 0;
    while (got < end) {
        int r = read(fd, m + got, end - got > 1024 * 1024 ? 1024 * 1024 : end - got);
        if (r <= 0)
            break;
        got += r;
    }
    if (got != end) {
        free(m);
        return;
    }
    file_whole[id] = m, file_whole_len[id] = end, whole_total += end;
    l_info("IO: %s kept in RAM (%u KB, %u KB in all)", file_paths[id], (unsigned)(end / 1024), whole_total / 1024);
}
static struct blk {
    int file, len;
    uint32_t index, stamp;
    uint8_t *data;
} blks[BLK_N];
static uint32_t blk_clock;
static struct {
    int fd, file;
} parked[PARK_MAX];
static pthread_mutex_t fdbuf_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct fdbuf *fdbuf_get(int fd) {
    for (int i = 0; i < FDBUF_MAX; i++)
        if (fdbufs[i].used && fdbufs[i].fd == fd)
            return &fdbufs[i];
    return NULL;
}
static int file_id(const char *path) {
    for (int i = 0; i < FILE_IDS; i++) {
        if (!file_paths[i]) {
            file_paths[i] = strdup(path);
            return i;
        }
        if (!strcmp(file_paths[i], path))
            return i;
    }
    return -1;
}
// a parked descriptor for this path (removed from the park), or -1
static int park_take(const char *path) {
    int id = -1;
    for (int i = 0; i < FILE_IDS && file_paths[i]; i++)
        if (!strcmp(file_paths[i], path))
            id = i;
    if (id < 0)
        return -1;
    for (int i = 0; i < PARK_MAX; i++)
        if (parked[i].fd > 0 && parked[i].file == id) {
            int fd = parked[i].fd;
            parked[i].fd = 0;
            return fd;
        }
    return -1;
}
void fdbuf_open_path(int fd, const char *path) {
    pthread_mutex_lock(&fdbuf_mtx);
    struct fdbuf *b = fdbuf_get(fd);
    if (b)
        b->used = 0; // stale entry of a reused descriptor
    for (int i = 0; i < FDBUF_MAX; i++)
        if (!fdbufs[i].used) {
            fdbufs[i] = (struct fdbuf){fd, file_id(path), 0, 1};
            whole_load(fd, fdbufs[i].file);
            break;
        }
    pthread_mutex_unlock(&fdbuf_mtx);
}
void fdbuf_open(int fd, int readonly) { // descriptors without a path (kept for callers outside dx_open)
    pthread_mutex_lock(&fdbuf_mtx);
    struct fdbuf *b = fdbuf_get(fd);
    if (b)
        b->used = 0;
    pthread_mutex_unlock(&fdbuf_mtx);
}
// 1 = the descriptor was parked (the caller must not close it)
int fdbuf_close(int fd) {
    int park = 0;
    pthread_mutex_lock(&fdbuf_mtx);
    struct fdbuf *b = fdbuf_get(fd);
    if (b) {
        b->used = 0;
        if (b->file >= 0) {
            int slot = -1;
            for (int i = 0; i < PARK_MAX && slot < 0; i++)
                if (parked[i].fd <= 0)
                    slot = i;
            if (slot < 0) { // full: close the oldest
                close(parked[0].fd);
                memmove(&parked[0], &parked[1], sizeof(parked[0]) * (PARK_MAX - 1));
                slot = PARK_MAX - 1;
            }
            parked[slot].fd = fd, parked[slot].file = b->file;
            park = 1;
        }
    }
    pthread_mutex_unlock(&fdbuf_mtx);
    return park;
}
static const char *fdbuf_path(int fd) {
    struct fdbuf *b = fdbuf_get(fd);
    return b && b->file >= 0 ? file_paths[b->file] : NULL;
}
static void cache_forget_path(const char *p) {
    pthread_mutex_lock(&fdbuf_mtx);
    int id = -1;
    for (int i = 0; i < FILE_IDS && file_paths[i]; i++)
        if (!strcmp(file_paths[i], p))
            id = i;
    if (id >= 0) {
        for (int i = 0; i < BLK_N; i++)
            if (blks[i].data && blks[i].file == id)
                blks[i].file = -1;
        if (file_whole[id]) {
            whole_total -= file_whole_len[id];
            free(file_whole[id]);
            file_whole[id] = NULL;
        }
        for (int i = 0; i < PARK_MAX; i++)
            if (parked[i].fd > 0 && parked[i].file == id)
                close(parked[i].fd), parked[i].fd = 0;
    }
    pthread_mutex_unlock(&fdbuf_mtx);
}
// cached block (file, index), read from the card on a miss; NULL on error
static struct blk *blk_get(int fd, int file, uint32_t index) {
    struct blk *lru = &blks[0];
    for (int i = 0; i < BLK_N; i++) {
        if (blks[i].data && blks[i].file == file && blks[i].index == index) {
            blks[i].stamp = ++blk_clock;
            return &blks[i];
        }
        if (!blks[i].data || blks[i].stamp < lru->stamp)
            lru = &blks[i];
        if (!blks[i].data)
            break;
    }
    if (!lru->data && !(lru->data = malloc(FDBUF_SIZE)))
        return NULL;
    lseek(fd, (off_t)index * FDBUF_SIZE, SEEK_SET);
    int r = read(fd, lru->data, FDBUF_SIZE);
    if (r < 0) {
        lru->file = -1;
        return NULL;
    }
    lru->file = file, lru->index = index, lru->len = r, lru->stamp = ++blk_clock;
    return lru;
}
static int dx_read_impl(int fd, void *buf, size_t n) {
    pthread_mutex_lock(&fdbuf_mtx);
    struct fdbuf *b = fdbuf_get(fd);
    if (!b || b->file < 0) {
        pthread_mutex_unlock(&fdbuf_mtx);
        return read(fd, buf, n);
    }
    uint8_t *out = buf;
    size_t done = 0;
    if (file_whole[b->file]) { // whole file in RAM
        uint32_t len = file_whole_len[b->file];
        if (b->pos < len) {
            done = n < len - b->pos ? n : len - b->pos;
            memcpy(out, file_whole[b->file] + b->pos, done);
            b->pos += done;
        }
        pthread_mutex_unlock(&fdbuf_mtx);
        return (int)done;
    }
    if (n >= 4 * FDBUF_SIZE) { // big read (whole texture / sound): straight from the card, not cached
        lseek(fd, (off_t)b->pos, SEEK_SET);
        int r = read(fd, out, n);
        if (r > 0)
            b->pos += r, done = r;
        pthread_mutex_unlock(&fdbuf_mtx);
        return (int)done;
    }
    while (done < n) {
        uint32_t index = (uint32_t)(b->pos / FDBUF_SIZE), off = (uint32_t)(b->pos % FDBUF_SIZE);
        struct blk *k = blk_get(fd, b->file, index);
        if (!k || (int)off >= k->len)
            break; // error / end of file
        size_t c = (size_t)(k->len - off);
        if (c > n - done)
            c = n - done;
        memcpy(out + done, k->data + off, c);
        done += c, b->pos += c;
        if (k->len < FDBUF_SIZE && b->pos >= (int64_t)index * FDBUF_SIZE + k->len)
            break; // last block of the file
    }
    pthread_mutex_unlock(&fdbuf_mtx);
    return (int)done;
}
static int dx_write(int fd, const void *buf, size_t n) {
    if (fd == 1 || fd == 2) { // stdout / stderr -> log
        char line[512];
        size_t k = n < sizeof(line) - 1 ? n : sizeof(line) - 1;
        memcpy(line, buf, k);
        while (k && (line[k - 1] == '\n' || line[k - 1] == '\r'))
            k--;
        line[k] = 0;
        l_info("guest fd%d: %s", fd, line);
        return (int)n;
    }
    return write(fd, buf, n);
}
// off_t is 64-bit on Darwin, and the iOS armv7 ABI does NOT align 64-bit arguments to an even register pair
// (unlike AAPCS): lseek(fd r0, offset r1:r2, whence r3) -> r0:r1.
static int64_t dx_lseek(int fd, uint32_t off_lo, int32_t off_hi, int whence) {
    int64_t off = ((int64_t)off_hi << 32) | off_lo;
    if (off > 0x7FFFFFFF || off < -0x7FFFFFFFLL) {
        errno = EOVERFLOW;
        return -1;
    }
    pthread_mutex_lock(&fdbuf_mtx);
    struct fdbuf *b = fdbuf_get(fd);
    if (b) {
        int64_t np = whence == SEEK_SET ? off : whence == SEEK_CUR ? b->pos + off : -1;
        if (whence == SEEK_END) {
            off_t end = lseek(fd, 0, SEEK_END);
            np = end < 0 ? -1 : end + off;
        }
        if (np >= 0)
            b->pos = np;
        pthread_mutex_unlock(&fdbuf_mtx);
        return np;
    }
    pthread_mutex_unlock(&fdbuf_mtx);
    return lseek(fd, (off_t)off, whence);
}
static int dx_access(const char *path, int mode) {
    char p[512];
    struct stat st;
    if (stat(darwin_path(path, p, sizeof(p)), &st) < 0) {
        errno = ENOENT;
        return -1;
    }
    return 0;
}

// struct dirent of iOS (64-bit inode layout, the plain _readdir symbol on armv7):
//   0 d_ino (u64), 8 d_seekoff (u64), 16 d_reclen (u16), 18 d_namlen (u16), 20 d_type (u8), 21 d_name[1024]
typedef struct {
    uint32_t magic;
    DIR *d;
    uint8_t ent[21 + 1024];
} dx_dir;
#define DX_DIR_MAGIC 0x44697221u
static void *dx_opendir(const char *path) {
    char p[512];
    darwin_path(path, p, sizeof(p));
    size_t l = strlen(p);
    while (l > 5 && p[l - 1] == '/') // "ux0:x/" -> "ux0:x"
        p[--l] = 0;
    DIR *d = opendir(p);
    if (!d) {
        l_debug("opendir(%s) -> NULL", p);
        return NULL;
    }
    dx_dir *x = calloc(1, sizeof(*x));
    x->magic = DX_DIR_MAGIC;
    x->d = d;
    return x;
}
static void *dx_readdir(dx_dir *x) {
    if (!x || x->magic != DX_DIR_MAGIC)
        return NULL;
    struct dirent *e = readdir(x->d);
    if (!e)
        return NULL;
    memset(x->ent, 0, 21);
    uint64_t ino = 1;
    memcpy(x->ent, &ino, 8);
    uint16_t reclen = sizeof(x->ent), namlen = strnlen(e->d_name, 1023);
    memcpy(x->ent + 16, &reclen, 2);
    memcpy(x->ent + 18, &namlen, 2);
    x->ent[20] = SCE_S_ISDIR(e->d_stat.st_mode) ? 4 /* DT_DIR */ : 8 /* DT_REG */;
    memcpy(x->ent + 21, e->d_name, namlen);
    x->ent[21 + namlen] = 0;
    return x->ent;
}
static int dx_closedir(dx_dir *x) {
    if (!x || x->magic != DX_DIR_MAGIC)
        return -1;
    closedir(x->d);
    x->magic = 0;
    free(x);
    return 0;
}

// realpath: there are no links; just normalise "//" and "/./" and drop a trailing '/'.
static char *dx_realpath(const char *path, char *resolved) {
    if (!path) {
        errno = EINVAL;
        return NULL;
    }
    char tmp[1024];
    size_t o = 0;
    for (const char *c = path; *c && o < sizeof(tmp) - 1; c++) {
        if (*c == '/' && o && tmp[o - 1] == '/')
            continue;
        if (*c == '.' && o && tmp[o - 1] == '/' && (c[1] == '/' || !c[1])) {
            if (c[1])
                c++;
            continue;
        }
        tmp[o++] = *c;
    }
    while (o > 1 && tmp[o - 1] == '/')
        o--;
    tmp[o] = 0;
    char p[512];
    struct stat st;
    if (stat(darwin_path(tmp, p, sizeof(p)), &st) < 0) {
        errno = ENOENT;
        return NULL;
    }
    if (!resolved)
        return strdup(tmp);
    snprintf(resolved, 1024, "%s", tmp); // PATH_MAX on Darwin
    return resolved;
}
static int dx_readlink(const char *path, char *buf, size_t n) {
    errno = EINVAL; // not a link
    return -1;
}
static char *dx_getenv(const char *name) {
    static char home[256];
    if (name && !strcmp(name, "HOME")) {
        snprintf(home, sizeof(home), "%s", DATA_PATH);
        home[strlen(home) - 1] = 0; // like NSHomeDirectory
        return home;
    }
    return NULL;
}
static int dx_poll(void *fds, unsigned n, int timeout) { return 0; }
static int dx_sched_yield(void) {
    int g = gles_yield_begin();
    int r = sched_yield();
    gles_yield_end(g);
    return r;
}

static int dx_snprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    words w = {&ap, NULL};
    int r = darwin_vformat(buf, size, fmt, &w);
    va_end(ap);
    return r;
}
static int dx___snprintf_chk(char *buf, size_t size, int flag, size_t len, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    words w = {&ap, NULL};
    int r = darwin_vformat(buf, size, fmt, &w);
    va_end(ap);
    return r;
}
static int dx_asprintf(char **out, const char *fmt, ...) {
    char tmp[4096];
    va_list ap;
    va_start(ap, fmt);
    words w = {&ap, NULL};
    int r = darwin_vformat(tmp, sizeof(tmp), fmt, &w);
    va_end(ap);
    *out = strdup(tmp);
    return r;
}
static int dx_vasprintf(char **out, const char *fmt, const uint32_t *ap) {
    char tmp[4096];
    words w = {NULL, ap};
    int r = darwin_vformat(tmp, sizeof(tmp), fmt, &w);
    *out = strdup(tmp);
    return r;
}
static int dx_fprintf(FILE *f, const char *fmt, ...) {
    char tmp[2048];
    va_list ap;
    va_start(ap, fmt);
    words w = {&ap, NULL};
    int r = darwin_vformat(tmp, sizeof(tmp), fmt, &w);
    va_end(ap);
    if (f == stderr || f == stdout)
        l_info("guest: %s", tmp);
    else
        fputs(tmp, f);
    return r;
}
static int dx_printf(const char *fmt, ...) {
    char tmp[2048];
    va_list ap;
    va_start(ap, fmt);
    words w = {&ap, NULL};
    int r = darwin_vformat(tmp, sizeof(tmp), fmt, &w);
    va_end(ap);
    l_info("guest: %s", tmp);
    return r;
}
static void dx_perror(const char *s) { l_warn("perror: %s: %s", s ? s : "", strerror(errno)); }

// ---------------------------------------------------------------- strings / memory / misc

static char *dx_strnstr(const char *s, const char *find, size_t n) {
    size_t l = strlen(find);
    if (!l)
        return (char *)s;
    for (; n >= l && *s; s++, n--)
        if (!strncmp(s, find, l))
            return (char *)s;
    return NULL;
}
static void dx_memset_pattern16(void *b, const void *pat, size_t n) {
    uint8_t *p = b;
    for (size_t i = 0; i < n; i++)
        p[i] = ((const uint8_t *)pat)[i & 15];
}
static void *dx_valloc(size_t n) { return memalign(4096, n); }
static void *bsearch_cmp;
static int bsearch_tramp(const void *a, const void *b) { return (int)call_guest(bsearch_cmp, (uint32_t)a, (uint32_t)b, 0, 0); }
static void *dx_bsearch(const void *key, const void *base, size_t n, size_t sz, void *cmp) {
    void *prev = bsearch_cmp;
    bsearch_cmp = cmp;
    void *r = bsearch(key, base, n, sz, bsearch_tramp);
    bsearch_cmp = prev;
    return r;
}
static uint32_t dx_arc4random(void) { return (uint32_t)rand() << 16 ^ (uint32_t)rand(); }
static void dx_srandomdev(void) { srandom((unsigned)sceKernelGetProcessTimeWide()); }
static uint32_t dx_getuid(void) { return 501; }
static uint32_t dx_mach_thread_self(void) { return sceKernelGetThreadId(); }

// struct utsname: 5 x char[256]
static int dx_uname(char *u) {
    memset(u, 0, 5 * 256);
    strcpy(u, "Darwin");
    strcpy(u + 256, "PSVita");
    strcpy(u + 512, "10.4.0");
    strcpy(u + 768, "Darwin Kernel Version 10.4.0");
    strcpy(u + 1024, "iPhone2,1");
    return 0;
}
// sysctl(mib): CTL_HW (6) HW_MACHINE (1), HW_NCPU (3), HW_PHYSMEM (5), HW_USERMEM (6), HW_PAGESIZE (7)
static int dx_sysctl(const int *mib, unsigned n, void *old, size_t *oldlen, void *newp, size_t newlen) {
    if (n >= 2 && mib[0] == 6) {
        if (mib[1] == 1 || mib[1] == 2) { // HW_MACHINE / HW_MODEL
            const char *m = mib[1] == 1 ? "iPhone2,1" : "N88AP";
            size_t len = strlen(m) + 1;
            if (old && *oldlen >= len)
                memcpy(old, m, len);
            *oldlen = len;
            return 0;
        }
        uint32_t v = mib[1] == 4 ? 1234 /* HW_BYTEORDER: little endian (EA/Bight streams swap on it) */ : mib[1] == 3 ? 1 : mib[1] == 7 ? 4096 : mib[1] == 5 || mib[1] == 6 ? 256u << 20 : 0;
        if (v) {
            if (old && *oldlen >= 4)
                *(uint32_t *)old = v;
            *oldlen = 4;
            return 0;
        }
    }
    errno = ENOENT;
    return -1;
}

// ---------------------------------------------------------------- ctype (Darwin runetype table)

// _RuneLocale: magic[8], encoding[32], sgetrune, sputrune, invalid_rune, runetype[256], maplower[256], mapupper[256]
#define RT_A 0x100
#define RT_C 0x200
#define RT_D 0x400
#define RT_G 0x800
#define RT_L 0x1000
#define RT_P 0x2000
#define RT_S 0x4000
#define RT_U 0x8000
#define RT_X 0x10000
#define RT_B 0x20000
#define RT_R 0x40000
typedef struct {
    char magic[8], encoding[32];
    void *sgetrune, *sputrune;
    int32_t invalid_rune;
    uint32_t runetype[256];
    int32_t maplower[256], mapupper[256];
    uint8_t rest[64];
} darwin_rune_locale;
static darwin_rune_locale dx_DefaultRuneLocale;
static void rune_init(void) {
    darwin_rune_locale *r = &dx_DefaultRuneLocale;
    memcpy(r->magic, "RuneMagA", 8);
    strcpy(r->encoding, "NONE");
    r->invalid_rune = 0xFFFD;
    for (int c = 0; c < 256; c++) {
        uint32_t t = 0;
        if (c < 128) {
            if (isalpha(c))
                t |= RT_A;
            if (iscntrl(c))
                t |= RT_C;
            if (isdigit(c))
                t |= RT_D | (c - '0');
            if (isgraph(c))
                t |= RT_G;
            if (islower(c))
                t |= RT_L;
            if (ispunct(c))
                t |= RT_P;
            if (isspace(c))
                t |= RT_S;
            if (isupper(c))
                t |= RT_U;
            if (isxdigit(c)) {
                t |= RT_X;
                if (!isdigit(c))
                    t |= 10 + (tolower(c) - 'a');
            }
            if (c == ' ' || c == '\t')
                t |= RT_B;
            if (isprint(c))
                t |= RT_R;
        }
        r->runetype[c] = t;
        r->maplower[c] = c < 128 ? tolower(c) : c;
        r->mapupper[c] = c < 128 ? toupper(c) : c;
    }
}
static uint32_t dx___maskrune(int c, uint32_t mask) { return c >= 0 && c < 256 ? dx_DefaultRuneLocale.runetype[c] & mask : 0; }
static int dx___tolower(int c) { return c >= 0 && c < 128 ? tolower(c) : c; }
static int dx___toupper(int c) { return c >= 0 && c < 128 ? toupper(c) : c; }

// ---------------------------------------------------------------- math (softfp)

SOFTFP static double mx_acos(double x) { return acos(x); }
SOFTFP static double mx_asin(double x) { return asin(x); }
SOFTFP static double mx_atan(double x) { return atan(x); }
SOFTFP static double mx_tan(double x) { return tan(x); }
SOFTFP static double mx_exp(double x) { return exp(x); }
SOFTFP static double mx_log(double x) { return log(x); }
SOFTFP static double mx_sqrt(double x) { return sqrt(x); }
SOFTFP static double mx_ceil(double x) { return ceil(x); }
SOFTFP static double mx_fabs(double x) { return fabs(x); }
SOFTFP static double mx_round(double x) { return round(x); }
SOFTFP static double mx_atof(const char *s) { return atof(s); }
SOFTFP static double mx_strtod(const char *s, char **e) { return strtod(s, e); }
SOFTFP static float mx_asinf(float x) { return asinf(x); }
SOFTFP static float mx_atanf(float x) { return atanf(x); }
SOFTFP static float mx_atan2f(float y, float x) { return atan2f(y, x); }
SOFTFP static float mx_ceilf(float x) { return ceilf(x); }
SOFTFP static float mx_powf(float x, float y) { return powf(x, y); }
SOFTFP static float mx_sqrtf(float x) { return sqrtf(x); }
SOFTFP static float mx_fabsf(float x) { return fabsf(x); }
SOFTFP static float mx_fmodf(float x, float y) { return fmodf(x, y); }
SOFTFP static float mx_roundf(float x) { return roundf(x); }
SOFTFP static float mx_logf2(float x) { return log2f(x); }
SOFTFP static float mx_exp2f(float x) { return exp2f(x); }
SOFTFP static float mx_strtof(const char *s, char **e) { return strtof(s, e); }
SOFTFP static float mx_modff(float x, float *ip) { return modff(x, ip); }
SOFTFP static long mx_lroundf(float x) { return lroundf(x); }
SOFTFP static float mx_truncf(float x) { return truncf(x); }
SOFTFP static float mx_floorf2(float x) { return floorf(x); }
// Darwin __fpclassify: FP_NAN 1, FP_INFINITE 2, FP_ZERO 3, FP_NORMAL 4, FP_SUBNORMAL 5
SOFTFP static int mx___fpclassify(double x) {
    switch (fpclassify(x)) {
    case FP_NAN: return 1;
    case FP_INFINITE: return 2;
    case FP_ZERO: return 3;
    case FP_SUBNORMAL: return 5;
    default: return 4;
    }
}
SOFTFP static int mx___fpclassifyf(float x) { return mx___fpclassify(x); }

// ---------------------------------------------------------------- networking extras (offline)

static const char *dx_inet_ntop(int af, const void *src, char *dst, unsigned size) {
    const uint8_t *b = src;
    if (af == 2 && size >= 16) {
        snprintf(dst, size, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
        return dst;
    }
    return NULL;
}

// ---------------------------------------------------------------- old libstdc++ ABI (forwarded to the host)

extern void _ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_(void);
extern void _ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base(void);
extern void _ZSt18_Rb_tree_incrementPKSt18_Rb_tree_node_base(void);
extern void _ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base(void);
extern void _ZSt18_Rb_tree_decrementPKSt18_Rb_tree_node_base(void);
extern void _ZSt28_Rb_tree_rebalance_for_erasePSt18_Rb_tree_node_baseRS_(void);
extern void _ZNSt15_List_node_base4hookEPS_(void);
extern void _ZNSt15_List_node_base6unhookEv(void);
extern void _ZNKSs12find_last_ofEPKcj(void);
extern void _ZNKSs13find_first_ofERKSsj(void);
extern void _ZNKSs17find_first_not_ofERKSsj(void);
extern void _ZNKSs4findEPKcj(void);
extern void _ZNKSs4findERKSsj(void);
extern void _ZNKSs4sizeEv(void);
extern void _ZNKSs5c_strEv(void);
extern void _ZNKSs6lengthEv(void);
extern void _ZNKSs6substrEjj(void);
extern void _ZNKSs7compareEPKc(void);
extern void _ZNKSsixEj(void);
extern void _ZNSs3endEv(void);
extern void _ZNSs4_Rep10_M_destroyERKSaIcE(void);
extern void _ZNSs5beginEv(void);
extern void _ZNSs5eraseEN9__gnu_cxx17__normal_iteratorIPcSsEE(void);
extern void _ZNSs6appendEPKc(void);
extern void _ZNSs6appendEPKcj(void);
extern void _ZNSs6appendERKSs(void);
extern void _ZNSs6assignEPKcj(void);
extern void _ZNSs6assignERKSs(void);
extern void _ZNSs7reserveEj(void);
extern void _ZNSsC1Ev(void);
extern void _ZNSsaSEPKc(void);
extern void _ZNSsaSERKSs(void);
extern void _ZNSt15_List_node_base4swapERS_S0_(void);
extern void _ZNSt15_List_node_base8transferEPS_S0_(void);
extern void _ZSt20__throw_out_of_rangePKc(void);
extern char _ZNSs4_Rep20_S_empty_rep_storageE[];
extern void _ZNSsC1EPKcRKSaIcE(void);
extern void _ZNSsC1ERKSs(void);
extern void _ZNSsD1Ev(void);
extern void _ZNKSs7compareERKSs(void);
extern void _ZNSaIcEC1Ev(void);
extern void _ZNSaIcED1Ev(void);
extern void _ZSt9terminatev(void);

static void dx_throw_bad_alloc(void) { fatal_error("std::__throw_bad_alloc (out of memory)"); }
static void dx_throw_length_error(const char *s) { fatal_error("std::__throw_length_error: %s", s ? s : ""); }
static void dx_cxa_rethrow(void) { fatal_error("__cxa_rethrow: C++ rethrow is not supported"); }

// ---------------------------------------------------------------- Objective-C runtime extras

static void dx_objc_exception_throw(id e) {
    fatal_error("objc_exception_throw: %s", e ? ns_cstr((id)msg(e, "reason")) : "nil");
}
static id dx_objc_begin_catch(void *e) { return NULL; }
static uint32_t dx_objc_ehtype_NSException[3];
static void *dx_class_copyPropertyList(void *cls, uint32_t *count) {
    if (count)
        *count = 0;
    return NULL;
}
static const char *dx_property_getName(void *p) { return p ? *(const char **)p : ""; }
static const char *dx_property_getAttributes(void *p) { return p ? ((const char **)p)[1] : ""; }
static int dx_dladdr(const void *addr, void *info) { return 0; }

#define DX(name, fn) {"_" #name, (uintptr_t)(fn), 0}
#define DV(name, var) {"_" #name, (uintptr_t)(var), 1}
extern void d_setjmp(void), d_longjmp(void); // asm.S: raw entries
static void dx_abort(void) {
    extern void objc_trace_dump(void);
    objc_trace_dump();
    fatal_error("guest called abort()");
}
static int dx_sig_zero(void) { return 0; }
// NXGetLocalArchInfo / NXGetArchInfoFromCpuType (crash reporters, SDKs): {name, cputype, cpusubtype, byteorder,
// description}. Returning NULL crashed on the console (Vita3K reads address 0 without faulting).
static const struct {
    const char *name;
    int cputype, cpusubtype, byteorder;
    const char *description;
} dx_arch_armv7 = {"armv7", 12, 9, 1 /* NX_LittleEndian */, "arm v7"};
static const void *dx_NXGetLocalArchInfo(void) { return &dx_arch_armv7; }
static const void *dx_NXGetArchInfoFromCpuType(int t, int sub) { return &dx_arch_armv7; }
// Fast single-precision sin / cos (Cephes sinf/cosf: Cody-Waite reduction by pi/4, degree-7/8 polynomials, ~1 ulp):
// the game calls them ~1000 times per frame (__sincosf_stret, sinf); newlib's versions were several times slower.
// |x| >= 8192: newlib (exact reduction needed).
static void fast_sincosf(float x, float *s, float *c) {
    float ax = fabsf(x);
    if (!(ax < 8192.0f)) {
        *s = sinf(x), *c = cosf(x);
        return;
    }
    int j = (int)(ax * 1.27323954473516f); // 4/pi
    float y = (float)j;
    if (j & 1)
        j++, y += 1.0f;
    float z = ((ax - y * 0.78515625f) - y * 2.4187564849853515625e-4f) - y * 3.77489497744594108e-8f;
    float zz = z * z;
    float ps = ((-1.9515295891e-4f * zz + 8.3321608736e-3f) * zz - 1.6666654611e-1f) * zz * z + z;
    float pc = ((2.443315711809948e-5f * zz - 1.388731625493765e-3f) * zz + 4.166664568298827e-2f) * zz * zz -
               0.5f * zz + 1.0f;
    int js = j & 7, jc = js;
    float sgs = x < 0 ? -1.0f : 1.0f, sgc = 1.0f;
    if (js > 3)
        sgs = -sgs, js -= 4;
    if (jc > 3)
        sgc = -sgc, jc -= 4;
    if (jc > 1)
        sgc = -sgc;
    *s = sgs * (js == 2 ? pc : ps);
    *c = sgc * (jc == 2 ? ps : pc);
}
// __sincosf_stret(x): {sin, cos} returned in memory (r0 = result, r1 = x bits)
static void dx_sincosf_stret(float *out, uint32_t xb) {
    float x;
    memcpy(&x, &xb, 4);
    fast_sincosf(x, &out[0], &out[1]);
}
// __sincos_stret(x): {sin, cos} doubles (r0 = result, r2:r3 = x after alignment? x in r1:r2 on iOS armv7)
static void dx_sincos_stret(double *out, uint32_t lo, uint32_t hi) {
    uint64_t b = (uint64_t)hi << 32 | lo;
    double x;
    memcpy(&x, &b, 8);
    out[0] = sin(x), out[1] = cos(x);
} // sigaction / sigprocmask / sigaltstack: no signals here

const import_entry darwin_ext_imports[] = {
    {"_setjmp", (uintptr_t)d_setjmp, 1}, {"__setjmp", (uintptr_t)d_setjmp, 1}, {"_sigsetjmp", (uintptr_t)d_setjmp, 1},
    {"_longjmp", (uintptr_t)d_longjmp, 1}, {"__longjmp", (uintptr_t)d_longjmp, 1},
    {"_siglongjmp", (uintptr_t)d_longjmp, 1}, DX(abort, dx_abort), DX(sigaction, dx_sig_zero),
    DX(sigprocmask, dx_sig_zero), DX(sigaltstack, dx_sig_zero), DX(__sincosf_stret, dx_sincosf_stret),
    DX(__sincos_stret, dx_sincos_stret), DX(NXGetLocalArchInfo, dx_NXGetLocalArchInfo),
    DX(NXGetArchInfoFromCpuType, dx_NXGetArchInfoFromCpuType),
    // stdio
    DX(__srget, dx___srget), DX(fileno, fileno), DX(flockfile, dx_void), DX(funlockfile, dx_void),
    DX(stat, dx_stat), DX(lstat, dx_stat), DX(fstat, dx_fstat), DX(unlink, dx_unlink), DX(remove, dx_unlink),
    DX(symlink, dx_fail), DX(snprintf, dx_snprintf), DX(__snprintf_chk, dx___snprintf_chk),
    DX(asprintf, dx_asprintf), DX(vasprintf, dx_vasprintf), DX(fprintf, dx_fprintf), DX(printf, dx_printf),
    DX(perror, dx_perror), DX(fgets, fgets), DX(fgetc, fgetc), DX(fputc, fputc), DX(ungetc, ungetc),
    DX(rewind, rewind), DX(setvbuf, setvbuf), DX(getc, fgetc), DX(putc, fputc),
    // POSIX file descriptors / directories
    DX(open, dx_open), DX(read, dx_read), DX(write, dx_write), DX(lseek, dx_lseek), DX(access, dx_access),
    DX(fsync, dx_zero), DX(opendir, dx_opendir), DX(readdir, dx_readdir), DX(closedir, dx_closedir),
    DX(realpath, dx_realpath), {"_realpath$DARWIN_EXTSN", (uintptr_t)dx_realpath, 0}, DX(readlink, dx_readlink),
    DX(getenv, dx_getenv), DX(getpwuid, dx_null), DX(poll, dx_poll),
    DX(getsockname, d_net_fail), DX(recvfrom, d_net_fail), DX(sendto, d_net_fail),
    // strings / memory
    DX(strchr, strchr), DX(strrchr, strrchr), DX(strncmp, strncmp), DX(strcasecmp, strcasecmp),
    DX(strncasecmp, strncasecmp), DX(strcat, strcat), DX(strncat, strncat), DX(strdup, strdup),
    DX(strcspn, strcspn), DX(strspn, strspn), DX(strpbrk, strpbrk), DX(strnstr, dx_strnstr),
    DX(strtol, strtol), DX(strtoul, strtoul), DX(strtoll, strtoll), DX(strtoull, strtoull),
    DX(strerror, strerror), DX(atol, atol), DX(atoll, atoll), DX(abs, abs), DX(labs, labs),
    DX(memset_pattern16, dx_memset_pattern16), DX(valloc, dx_valloc), DX(bsearch, dx_bsearch),
    DX(toupper, toupper), DX(tolower, tolower), DX(__tolower, dx___tolower), DX(__toupper, dx___toupper),
    DX(__maskrune, dx___maskrune), DV(_DefaultRuneLocale, &dx_DefaultRuneLocale),
    // random / time / system
    DX(random, random), DX(srandom, srandom), DX(srandomdev, dx_srandomdev), DX(arc4random, dx_arc4random),
    DX(time, time), DX(localtime, localtime), DX(localtime_r, localtime_r), DX(gmtime, gmtime),
    DX(gmtime_r, gmtime_r), DX(mktime, mktime), DX(strftime, strftime), DX(clock, clock),
    DX(getuid, dx_getuid), DX(getgid, dx_getuid), DX(geteuid, dx_getuid), DX(getpid, dx_getuid),
    DX(mach_thread_self, dx_mach_thread_self), DX(uname, dx_uname), DX(sysctl, dx_sysctl),
    DX(dladdr, dx_dladdr), DX(sched_yield, dx_sched_yield),
    // network extras (offline)
    DX(getifaddrs, dx_fail), DX(freeifaddrs, dx_void), DX(if_nametoindex, dx_zero), DX(inet_ntop, dx_inet_ntop),
    // pthread attributes (the Darwin attr is opaque; pthread_create ignores it)
    DX(pthread_attr_init, dx_zero), DX(pthread_attr_destroy, dx_zero), DX(pthread_attr_setdetachstate, dx_zero),
    DX(pthread_attr_setstacksize, dx_zero), DX(pthread_attr_setschedparam, dx_zero),
    DX(pthread_attr_getschedparam, dx_zero), DX(pthread_attr_setschedpolicy, dx_zero),
    // math (softfp)
    DX(acos, mx_acos), DX(asin, mx_asin), DX(atan, mx_atan), DX(tan, mx_tan), DX(exp, mx_exp), DX(log, mx_log),
    DX(sqrt, mx_sqrt), DX(ceil, mx_ceil), DX(fabs, mx_fabs), DX(round, mx_round), DX(atof, mx_atof),
    DX(strtod, mx_strtod), DX(strtof, mx_strtof), DX(asinf, mx_asinf), DX(atanf, mx_atanf),
    DX(atan2f, mx_atan2f), DX(ceilf, mx_ceilf), DX(powf, mx_powf), DX(sqrtf, mx_sqrtf), DX(fabsf, mx_fabsf),
    DX(fmodf, mx_fmodf), DX(roundf, mx_roundf), DX(log2f, mx_logf2), DX(exp2f, mx_exp2f), DX(modff, mx_modff), DX(lroundf, mx_lroundf), DX(truncf, mx_truncf),
    DX(__fpclassify, mx___fpclassify), DX(__fpclassifyd, mx___fpclassify), DX(__fpclassifyf, mx___fpclassifyf),
    // zlib (same z_stream layout on 32-bit)
    DX(crc32, crc32), DX(adler32, adler32), DX(get_crc_table, get_crc_table), DX(deflate, deflate),
    DX(deflateEnd, deflateEnd), DX(deflateInit2_, deflateInit2_), DX(deflateInit_, deflateInit_),
    DX(inflate, inflate), DX(inflateEnd, inflateEnd), DX(inflateInit2_, inflateInit2_),
    DX(inflateInit_, inflateInit_), DX(inflateReset, inflateReset), DX(inflateReset2, inflateReset2),
    DX(inflateValidate, inflateValidate), DX(gzopen, gzopen), DX(gzclose, gzclose), DX(gzwrite, gzwrite),
    DX(gzread, gzread), DX(gzerror, gzerror), DX(compress, compress),
    DX(compress2, compress2), DX(uncompress, uncompress), DX(compressBound, compressBound),
    // old libstdc++ ABI
    DX(_ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_,
       _ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_),
    DX(_ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base, _ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base),
    DX(_ZSt18_Rb_tree_incrementPKSt18_Rb_tree_node_base, _ZSt18_Rb_tree_incrementPKSt18_Rb_tree_node_base),
    DX(_ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base, _ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base),
    DX(_ZSt18_Rb_tree_decrementPKSt18_Rb_tree_node_base, _ZSt18_Rb_tree_decrementPKSt18_Rb_tree_node_base),
    DX(_ZSt28_Rb_tree_rebalance_for_erasePSt18_Rb_tree_node_baseRS_,
       _ZSt28_Rb_tree_rebalance_for_erasePSt18_Rb_tree_node_baseRS_),
    DX(_ZNSt15_List_node_base4hookEPS_, _ZNSt15_List_node_base4hookEPS_),
    DX(_ZNSt15_List_node_base6unhookEv, _ZNSt15_List_node_base6unhookEv),
    DX(_ZNSsC1EPKcRKSaIcE, _ZNSsC1EPKcRKSaIcE), DX(_ZNSsC1ERKSs, _ZNSsC1ERKSs), DX(_ZNSsD1Ev, _ZNSsD1Ev),
    DX(_ZNKSs7compareERKSs, _ZNKSs7compareERKSs), DX(_ZNSaIcEC1Ev, _ZNSaIcEC1Ev), DX(_ZNSaIcED1Ev, _ZNSaIcED1Ev),
    DX(_ZNKSs12find_last_ofEPKcm, _ZNKSs12find_last_ofEPKcj),
    DX(_ZNKSs13find_first_ofERKSsm, _ZNKSs13find_first_ofERKSsj),
    DX(_ZNKSs17find_first_not_ofERKSsm, _ZNKSs17find_first_not_ofERKSsj),
    DX(_ZNKSs4findEPKcm, _ZNKSs4findEPKcj),
    DX(_ZNKSs4findERKSsm, _ZNKSs4findERKSsj),
    DX(_ZNKSs4sizeEv, _ZNKSs4sizeEv),
    DX(_ZNKSs5c_strEv, _ZNKSs5c_strEv),
    DX(_ZNKSs6lengthEv, _ZNKSs6lengthEv),
    DX(_ZNKSs6substrEmm, _ZNKSs6substrEjj),
    DX(_ZNKSs7compareEPKc, _ZNKSs7compareEPKc),
    DX(_ZNKSsixEm, _ZNKSsixEj),
    DX(_ZNSs3endEv, _ZNSs3endEv),
    DX(_ZNSs4_Rep10_M_destroyERKSaIcE, _ZNSs4_Rep10_M_destroyERKSaIcE),
    DX(_ZNSs5beginEv, _ZNSs5beginEv),
    DX(_ZNSs5eraseEN9__gnu_cxx17__normal_iteratorIPcSsEE, _ZNSs5eraseEN9__gnu_cxx17__normal_iteratorIPcSsEE),
    DX(_ZNSs6appendEPKc, _ZNSs6appendEPKc),
    DX(_ZNSs6appendEPKcm, _ZNSs6appendEPKcj),
    DX(_ZNSs6appendERKSs, _ZNSs6appendERKSs),
    DX(_ZNSs6assignEPKcm, _ZNSs6assignEPKcj),
    DX(_ZNSs6assignERKSs, _ZNSs6assignERKSs),
    DX(_ZNSs7reserveEm, _ZNSs7reserveEj),
    DX(_ZNSsC1Ev, _ZNSsC1Ev),
    DX(_ZNSsaSEPKc, _ZNSsaSEPKc),
    DX(_ZNSsaSERKSs, _ZNSsaSERKSs),
    DX(_ZNSt15_List_node_base4swapERS_S0_, _ZNSt15_List_node_base4swapERS_S0_),
    DX(_ZNSt15_List_node_base8transferEPS_S0_, _ZNSt15_List_node_base8transferEPS_S0_),
    DX(_ZSt20__throw_out_of_rangePKc, _ZSt20__throw_out_of_rangePKc),
    DV(_ZNSs4_Rep20_S_empty_rep_storageE, _ZNSs4_Rep20_S_empty_rep_storageE),
    DX(_ZSt9terminatev, _ZSt9terminatev), DX(_ZSt17__throw_bad_allocv, dx_throw_bad_alloc),
    DX(_ZSt20__throw_length_errorPKc, dx_throw_length_error), DX(__cxa_rethrow, dx_cxa_rethrow),
    // Objective-C runtime extras
    DX(objc_exception_throw, dx_objc_exception_throw), DX(objc_begin_catch, dx_objc_begin_catch),
    DX(objc_end_catch, dx_void), DX(__objc_personality_v0, dx_zero),
    DV(OBJC_EHTYPE_$_NSException, dx_objc_ehtype_NSException),
    DX(class_copyPropertyList, dx_class_copyPropertyList), DX(property_getName, dx_property_getName),
    DX(property_getAttributes, dx_property_getAttributes),
};
const int darwin_ext_imports_count = sizeof(darwin_ext_imports) / sizeof(darwin_ext_imports[0]);
#undef DX
#undef DV
