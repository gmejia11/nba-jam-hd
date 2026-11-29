/**
 * @file sqlite_vita.c
 * @brief SQLite for iOS games: VFS over sceIo for the vendored amalgamation (vendor/sqlite, built with
 *        SQLITE_OS_OTHER) and the sqlite3_* imports (Darwin paths, softfp doubles, guest destructors).
 */
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "../vendor/sqlite/sqlite3.h"
#include "darwin.h"
#include "hle.h"
#include "imports.h"
#include "log.h"
void file_cache_invalidate(void); // foundation.c
#include "macho.h"

#ifndef SCE_CST_SIZE
#define SCE_CST_SIZE 0x0004
#endif

// ---------------------------------------------------------------- VFS

typedef struct {
    sqlite3_file base;
    SceUID fd;
    char *delete_on_close;
} vita_file;

static int vf_close(sqlite3_file *f) {
    vita_file *v = (vita_file *)f;
    sceIoClose(v->fd);
    if (v->delete_on_close) {
        sceIoRemove(v->delete_on_close);
        file_cache_invalidate();
        free(v->delete_on_close);
    }
    return SQLITE_OK;
}
static int vf_read(sqlite3_file *f, void *buf, int n, sqlite3_int64 off) {
    int r = sceIoPread(((vita_file *)f)->fd, buf, n, off);
    if (r == n)
        return SQLITE_OK;
    if (r < 0)
        return SQLITE_IOERR_READ;
    memset((char *)buf + r, 0, n - r);
    return SQLITE_IOERR_SHORT_READ;
}
static int vf_write(sqlite3_file *f, const void *buf, int n, sqlite3_int64 off) {
    return sceIoPwrite(((vita_file *)f)->fd, buf, n, off) == n ? SQLITE_OK : SQLITE_IOERR_WRITE;
}
static int vf_truncate(sqlite3_file *f, sqlite3_int64 size) {
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    st.st_size = size;
    return sceIoChstatByFd(((vita_file *)f)->fd, &st, SCE_CST_SIZE) < 0 ? SQLITE_IOERR_TRUNCATE : SQLITE_OK;
}
static int vf_sync(sqlite3_file *f, int flags) {
    sceIoSyncByFd(((vita_file *)f)->fd, 0);
    return SQLITE_OK;
}
static int vf_size(sqlite3_file *f, sqlite3_int64 *size) {
    SceIoStat st;
    if (sceIoGetstatByFd(((vita_file *)f)->fd, &st) < 0)
        return SQLITE_IOERR_FSTAT;
    *size = st.st_size;
    return SQLITE_OK;
}
static int vf_lock(sqlite3_file *f, int level) { return SQLITE_OK; } // one process: no file locking
static int vf_check_reserved(sqlite3_file *f, int *out) {
    *out = 0;
    return SQLITE_OK;
}
static int vf_control(sqlite3_file *f, int op, void *arg) { return SQLITE_NOTFOUND; }
static int vf_sector(sqlite3_file *f) { return 512; }
static int vf_caps(sqlite3_file *f) { return 0; }

static const sqlite3_io_methods vita_io = {
    1, vf_close, vf_read, vf_write, vf_truncate, vf_sync, vf_size, vf_lock, vf_lock, vf_check_reserved, vf_control,
    vf_sector, vf_caps};

static int vfs_open(sqlite3_vfs *vfs, const char *name, sqlite3_file *f, int flags, int *out_flags) {
    vita_file *v = (vita_file *)f;
    memset(v, 0, sizeof(*v));
    char tmp[256];
    if (!name) { // temporary file
        static int seq;
        sceIoMkdir(DATA_PATH "tmp", 0777);
        snprintf(tmp, sizeof(tmp), DATA_PATH "tmp/sqlite_%d_%d.tmp", (int)(sceKernelGetProcessTimeWide() & 0xFFFFFF),
                 seq++);
        name = tmp;
        flags |= SQLITE_OPEN_DELETEONCLOSE | SQLITE_OPEN_CREATE;
    }
    int mode = flags & SQLITE_OPEN_READWRITE ? SCE_O_RDWR : SCE_O_RDONLY;
    if (flags & SQLITE_OPEN_CREATE)
        mode |= SCE_O_CREAT;
    if (flags & SQLITE_OPEN_EXCLUSIVE)
        mode |= SCE_O_EXCL;
    if (mode & SCE_O_CREAT)
        file_cache_invalidate();
    v->fd = sceIoOpen(name, mode, 0666);
    if (v->fd < 0) {
        l_debug("sqlite: open %s failed (0x%08X)", name, (unsigned)v->fd);
        return SQLITE_CANTOPEN;
    }
    if (flags & SQLITE_OPEN_DELETEONCLOSE)
        v->delete_on_close = strdup(name);
    if (out_flags)
        *out_flags = flags;
    v->base.pMethods = &vita_io;
    return SQLITE_OK;
}
static int vfs_delete(sqlite3_vfs *vfs, const char *name, int sync_dir) {
    file_cache_invalidate();
    int r = sceIoRemove(name);
    return r >= 0 || r == (int)0x80010002 ? SQLITE_OK : SQLITE_IOERR_DELETE; // 0x80010002: not found
}
static int vfs_access(sqlite3_vfs *vfs, const char *name, int flags, int *out) {
    SceIoStat st;
    *out = sceIoGetstat(name, &st) >= 0;
    return SQLITE_OK;
}
static int vfs_fullpath(sqlite3_vfs *vfs, const char *name, int n, char *out) {
    snprintf(out, n, "%s", name);
    return SQLITE_OK;
}
static int vfs_random(sqlite3_vfs *vfs, int n, char *out) {
    uint32_t seed = (uint32_t)sceKernelGetProcessTimeWide();
    for (int i = 0; i < n; i++) {
        seed = seed * 1103515245u + 12345u;
        out[i] = (char)(seed >> 16);
    }
    return n;
}
static int vfs_sleep(sqlite3_vfs *vfs, int us) {
    sceKernelDelayThread(us);
    return us;
}
static int vfs_time64(sqlite3_vfs *vfs, sqlite3_int64 *out) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    *out = (sqlite3_int64)210866760000000LL + (sqlite3_int64)tv.tv_sec * 1000 + tv.tv_usec / 1000; // julian ms
    return SQLITE_OK;
}
static int vfs_time(sqlite3_vfs *vfs, double *out) {
    sqlite3_int64 t;
    vfs_time64(vfs, &t);
    *out = t / 86400000.0;
    return SQLITE_OK;
}
static int vfs_last_error(sqlite3_vfs *vfs, int n, char *out) { return 0; }

static sqlite3_vfs vita_vfs = {
    2, sizeof(vita_file), 512, NULL, "vita", NULL, vfs_open, vfs_delete, vfs_access, vfs_fullpath, NULL, NULL, NULL,
    NULL, vfs_random, vfs_sleep, vfs_time, vfs_last_error, vfs_time64};

int sqlite3_os_init(void) { return sqlite3_vfs_register(&vita_vfs, 1); }
int sqlite3_os_end(void) { return SQLITE_OK; }

// ---------------------------------------------------------------- imports

// iOS path -> Vita path; SQLite's special names (":memory:", "" = temporary, "file:" URIs) pass through.
static const char *db_path(const char *path, char *out, size_t n) {
    if (!path || !*path || path[0] == ':' || !strncmp(path, "file:", 5)) {
        snprintf(out, n, "%s", path ? path : "");
        return out;
    }
    return darwin_path(path, out, n);
}
static int s_open(const char *path, sqlite3 **db) {
    char p[512];
    int r = sqlite3_open(db_path(path, p, sizeof(p)), db);
    l_info("sqlite3_open(%s) -> %d", p, r);
    return r;
}
static int s_open_v2(const char *path, sqlite3 **db, int flags, const char *vfs) {
    char p[512];
    int r = sqlite3_open_v2(db_path(path, p, sizeof(p)), db, flags, NULL);
    l_info("sqlite3_open_v2(%s, 0x%X) -> %d", p, flags, r);
    return r;
}
// destructor: SQLITE_STATIC (0) / SQLITE_TRANSIENT (-1), or a guest function (called once SQLite has a copy)
static int s_bind_text(sqlite3_stmt *st, int i, const char *t, int n, void *dtor) {
    int r = sqlite3_bind_text(st, i, t, n, dtor ? SQLITE_TRANSIENT : SQLITE_STATIC);
    if (dtor && dtor != (void *)-1)
        call_guest(dtor, (uint32_t)t, 0, 0, 0);
    return r;
}
static int s_bind_blob(sqlite3_stmt *st, int i, const void *b, int n, void *dtor) {
    int r = sqlite3_bind_blob(st, i, b, n, dtor ? SQLITE_TRANSIENT : SQLITE_STATIC);
    if (dtor && dtor != (void *)-1)
        call_guest(dtor, (uint32_t)b, 0, 0, 0);
    return r;
}
SOFTFP static int s_bind_double(sqlite3_stmt *st, int i, double v) { return sqlite3_bind_double(st, i, v); }
SOFTFP static double s_column_double(sqlite3_stmt *st, int i) { return sqlite3_column_double(st, i); }
// sqlite3_exec with a guest callback(arg, ncols, values, names)
typedef struct {
    void *fn, *arg;
} exec_cb;
static int exec_tramp(void *p, int n, char **v, char **names) {
    exec_cb *c = p;
    return (int)call_guest(c->fn, (uint32_t)c->arg, n, (uint32_t)v, (uint32_t)names);
}
static int s_exec(sqlite3 *db, const char *sql, void *cb, void *arg, char **err) {
    exec_cb c = {cb, arg};
    return sqlite3_exec(db, sql, cb ? exec_tramp : NULL, &c, err);
}

#define F(name, fn) {"_" #name, (uintptr_t)(fn), 0}
#define D(name) {"_" #name, (uintptr_t)(name), 0}
const import_entry sqlite_imports[] = {
    F(sqlite3_open, s_open), F(sqlite3_open_v2, s_open_v2), D(sqlite3_close), D(sqlite3_prepare),
    D(sqlite3_prepare_v2), D(sqlite3_step), D(sqlite3_reset), D(sqlite3_finalize), D(sqlite3_clear_bindings),
    D(sqlite3_bind_int), D(sqlite3_bind_int64), D(sqlite3_bind_null), F(sqlite3_bind_text, s_bind_text),
    F(sqlite3_bind_blob, s_bind_blob), F(sqlite3_bind_double, s_bind_double), D(sqlite3_column_int),
    D(sqlite3_column_int64), D(sqlite3_column_text), D(sqlite3_column_blob), D(sqlite3_column_bytes),
    D(sqlite3_column_count), D(sqlite3_column_type), D(sqlite3_column_name), F(sqlite3_column_double, s_column_double),
    D(sqlite3_changes), D(sqlite3_last_insert_rowid), D(sqlite3_errmsg), D(sqlite3_errcode), D(sqlite3_free),
    D(sqlite3_get_table), D(sqlite3_free_table), F(sqlite3_exec, s_exec), D(sqlite3_data_count),
    D(sqlite3_busy_timeout),
};
const int sqlite_imports_count = sizeof(sqlite_imports) / sizeof(sqlite_imports[0]);
