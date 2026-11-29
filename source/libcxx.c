/**
 * @file libcxx.c
 * @brief The parts of LLVM libc++ (std::__1, iOS 7+ games) that live in libc++.dylib, ABI compatible for armv7.
 * @details Templates (std::vector, std::map, std::stringstream...) are instantiated inside the game; it only
 *          imports the non-template pieces and the out-of-line members of std::string. Layouts (32-bit, the
 *          standard libc++ layout, checked in NBA JAM 1.1.71: byte 0 bit 0 = long string, data pointer at +8):
 *  - string: long {cap+1 | 1, size, data}; short {size << 1, char[11]} (capacity 10);
 *  - ios_base: vptr, fmtflags 4, precision 8, width 12, rdstate 16, exceptions 20, rdbuf 24, locale 28, ...(72);
 *    basic_ios adds tie 72, fill 76; streams reach their basic_ios through the virtual base offset (vptr[-3]);
 *  - basic_streambuf: vptr, locale 4, eback 8, gptr 12, egptr 16, pbase 20, pptr 24, epptr 28;
 *  - std::mutex / condition_variable = Darwin pthread_mutex_t / pthread_cond_t (darwin.c wrappers);
 *  - __shared_weak_count: vptr, shared owners 4, weak owners 8.
 *  Memory of the string buffers goes through the guest operator new / delete, since inlined game code frees them.
 *  The stream destructors do nothing: objects are never freed (as everywhere in this loader).
 */
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "imports.h"
#include "log.h"
#include "macho.h"

// ---------------------------------------------------------------- host access to other import tables
static void *imp_fn(const char *name) {
    const import_entry *e = imports_lookup(name);
    if (!e)
        fatal_error("libc++: %s not implemented by the loader", name);
    return (void *)e->addr;
}
#define IMP(var, type, name)                                                                                           \
    static __typeof__(type) var;                                                                                                 \
    if (!var)                                                                                                          \
        var = (type)imp_fn(name);

static void *gnew(size_t n) {
    IMP(f, void *(*)(size_t), "__Znwm");
    return f(n);
}
static void gdelete(void *p) {
    IMP(f, void (*)(void *), "__ZdlPv");
    f(p);
}

// ---------------------------------------------------------------- std::string
typedef struct {
    uint32_t cap; // allocated size | 1 (long)
    uint32_t size;
    char *data;
} lstr;
#define S_LONG(s) (((uint8_t *)(s))[0] & 1)
#define S_MIN_CAP 11

static uint32_t s_size(const void *s) { return S_LONG(s) ? ((const lstr *)s)->size : ((const uint8_t *)s)[0] >> 1; }
static char *s_data(void *s) { return S_LONG(s) ? ((lstr *)s)->data : (char *)s + 1; }
static uint32_t s_cap(const void *s) { return S_LONG(s) ? (((const lstr *)s)->cap & ~1u) - 1 : S_MIN_CAP - 1; }
static void s_set_size(void *s, uint32_t n) {
    if (S_LONG(s))
        ((lstr *)s)->size = n;
    else
        ((uint8_t *)s)[0] = (uint8_t)(n << 1);
    s_data(s)[n] = 0;
}
static uint32_t s_recommend(uint32_t n) { return n < S_MIN_CAP ? S_MIN_CAP - 1 : ((n + 16) & ~15u) - 1; }

// reallocates to hold at least n chars, keeping the content
static void s_grow(void *s, uint32_t n) {
    uint32_t cap = s_cap(s);
    if (n <= cap)
        return;
    uint32_t nc = s_recommend(n > 2 * cap ? n : 2 * cap);
    uint32_t sz = s_size(s);
    char *p = gnew(nc + 1);
    memcpy(p, s_data(s), sz + 1);
    if (S_LONG(s))
        gdelete(((lstr *)s)->data);
    lstr *l = s;
    l->cap = (nc + 1) | 1;
    l->size = sz;
    l->data = p;
}
static void s_init(void *s, const char *p, uint32_t n) {
    if (n < S_MIN_CAP) {
        ((uint8_t *)s)[0] = (uint8_t)(n << 1);
        memcpy((char *)s + 1, p, n);
        ((char *)s)[1 + n] = 0;
        return;
    }
    uint32_t cap = s_recommend(n);
    lstr *l = s;
    l->data = gnew(cap + 1);
    l->cap = (cap + 1) | 1;
    l->size = n;
    memcpy(l->data, p, n);
    l->data[n] = 0;
}
static void *s_assign(void *s, const char *p, uint32_t n) {
    if (n <= s_cap(s)) {
        memmove(s_data(s), p, n);
        s_set_size(s, n);
        return s;
    }
    char *tmp = malloc(n); // p may point into s
    memcpy(tmp, p, n);
    s_set_size(s, 0);
    s_grow(s, n);
    memcpy(s_data(s), tmp, n);
    s_set_size(s, n);
    free(tmp);
    return s;
}
static void *s_append(void *s, const char *p, uint32_t n) {
    uint32_t sz = s_size(s);
    if (sz + n > s_cap(s)) {
        char *tmp = malloc(n + 1);
        memcpy(tmp, p, n);
        s_grow(s, sz + n);
        memcpy(s_data(s) + sz, tmp, n);
        free(tmp);
    } else
        memmove(s_data(s) + sz, p, n);
    s_set_size(s, sz + n);
    return s;
}

static void *str_copy_ctor(void *s, void *o) {
    s_init(s, s_data(o), s_size(o));
    return s;
}
static void *str_substr_ctor(void *s, void *o, uint32_t pos, uint32_t n, void *alloc) {
    uint32_t sz = s_size(o);
    if (pos > sz)
        fatal_error("std::string: out_of_range (pos %u > size %u)", (unsigned)pos, (unsigned)sz);
    if (n > sz - pos)
        n = sz - pos;
    s_init(s, s_data(o) + pos, n);
    return s;
}
static void *str_dtor(void *s) {
    if (S_LONG(s))
        gdelete(((lstr *)s)->data);
    return s;
}
static void *str_assign_str(void *s, void *o) { return s == o ? s : s_assign(s, s_data(o), s_size(o)); }
static void *str_assign_char(void *s, int c) {
    char ch = (char)c;
    return s_assign(s, &ch, 1);
}
static void *str_assign_cstr(void *s, const char *p) { return s_assign(s, p, strlen(p)); }
static void *str_append_cstr(void *s, const char *p) { return s_append(s, p, strlen(p)); }
static void *str_append_n(void *s, const char *p, uint32_t n) { return s_append(s, p, n); }
static void str_push_back(void *s, int c) {
    char ch = (char)c;
    s_append(s, &ch, 1);
}
static void *str_insert(void *s, uint32_t pos, const char *p) {
    uint32_t sz = s_size(s), n = strlen(p);
    if (pos > sz)
        fatal_error("std::string::insert: out_of_range");
    char *tmp = malloc(n + 1);
    memcpy(tmp, p, n);
    s_grow(s, sz + n);
    char *d = s_data(s);
    memmove(d + pos + n, d + pos, sz - pos);
    memcpy(d + pos, tmp, n);
    free(tmp);
    s_set_size(s, sz + n);
    return s;
}
static void *str_erase(void *s, uint32_t pos, uint32_t n) {
    uint32_t sz = s_size(s);
    if (pos > sz)
        fatal_error("std::string::erase: out_of_range");
    if (n > sz - pos)
        n = sz - pos;
    char *d = s_data(s);
    memmove(d + pos, d + pos + n, sz - pos - n);
    s_set_size(s, sz - n);
    return s;
}
static void str_resize(void *s, uint32_t n, int c) {
    uint32_t sz = s_size(s);
    if (n <= sz) {
        s_set_size(s, n);
        return;
    }
    s_grow(s, n);
    memset(s_data(s) + sz, c, n - sz);
    s_set_size(s, n);
}
static void str_reserve(void *s, uint32_t n) { s_grow(s, n); }
// __grow_by(old_cap, delta_cap, old_sz, n_copy, n_del, n_add): new buffer of at least old_cap + delta_cap
// chars keeping [0, n_copy) and [n_copy + n_del, old_sz) (moved to n_copy + n_add); the caller sets the size.
static void str_grow_by(void *s, uint32_t old_cap, uint32_t delta, uint32_t old_sz, uint32_t n_copy,
                        uint32_t n_del, uint32_t n_add) {
    char *old = s_data(s);
    uint32_t want = old_cap + delta, nc = s_recommend(want > 2 * old_cap ? want : 2 * old_cap);
    char *p = gnew(nc + 1);
    if (n_copy)
        memcpy(p, old, n_copy);
    uint32_t tail = old_sz - n_del - n_copy;
    if (tail)
        memcpy(p + n_copy + n_add, old + n_copy + n_del, tail);
    if (old_cap + 1 != S_MIN_CAP)
        gdelete(old);
    lstr *l = s;
    l->data = p;
    l->cap = (nc + 1) | 1;
}
static int cmp_n(const char *a, uint32_t na, const char *b, uint32_t nb) {
    int r = memcmp(a, b, na < nb ? na : nb);
    return r ? r : na < nb ? -1 : na > nb ? 1 : 0;
}
static int str_compare_cstr(void *s, const char *p) { return cmp_n(s_data(s), s_size(s), p, strlen(p)); }
static int str_compare_sub(void *s, uint32_t pos, uint32_t n1, const char *p, uint32_t n2) {
    uint32_t sz = s_size(s);
    if (pos > sz)
        fatal_error("std::string::compare: out_of_range");
    if (n1 > sz - pos)
        n1 = sz - pos;
    return cmp_n(s_data(s) + pos, n1, p, n2);
}
// operator+(const char*, const string&): result by hidden pointer (r0)
static void *str_plus_cstr_str(void *ret, const char *a, void *b) {
    uint32_t na = strlen(a), nb = s_size(b);
    s_init(ret, a, na);
    s_append(ret, s_data(b), nb);
    return ret;
}

// ---------------------------------------------------------------- RTTI objects and exceptions
typedef struct {
    const void *vptr;
    const char *name;
    const void *base;
} ti_t;
static ti_t ti_exception, ti_bad_alloc, ti_logic_error, ti_length_error, ti_istream, ti_ostream, ti_iostream,
    ti_streambuf, ti_shared_count, ti_shared_weak, ti_pkc;
static uint32_t pointer_type_info_vt[8];
static uint32_t vt_length_error[5], vt_logic_error[5], vt_streambuf[16];

static const char *exc_what(void *e) { return "std::exception"; }
static void *exc_dtor(void *e) { return e; }
typedef struct {
    const void *vptr;
    const char *msg;
} logic_err;
static const char *logic_what(logic_err *e) { return e->msg; }
static void *logic_ctor(logic_err *e, const char *m) {
    e->vptr = &vt_logic_error[2];
    e->msg = strdup(m ? m : "");
    return e;
}
static void throw_fatal(const char *what) { fatal_error("libc++: %s thrown (not supported)", what); }
static void vec_throw_length(void *t) { throw_fatal("std::length_error (vector)"); }
static void vec_throw_range(void *t) { throw_fatal("std::out_of_range (vector)"); }
static void str_throw_length(void *t) { throw_fatal("std::length_error (string)"); }
static void throw_system_error(int ev, const char *what) {
    l_error("libc++: std::system_error(%d, %s) - ignored", ev, what ? what : "");
}
static void *terminate_handler;
static void *get_terminate(void) { return terminate_handler; }
static void *set_terminate(void *h) {
    void *o = terminate_handler;
    terminate_handler = h;
    return o;
}
static void cxx_terminate(void) { fatal_error("std::terminate()"); }
static uint8_t std_nothrow[4];
static void *new_nothrow(size_t n, void *nt) { return gnew(n); }
static void *cxa_current_exception_type(void) { return NULL; }
static void cxa_free_exception(void *p) {}
extern char *__cxa_demangle(const char *, char *, size_t *, int *); // host libstdc++
static char *cxa_demangle(const char *n, char *buf, size_t *len, int *status) {
    return __cxa_demangle(n, buf, len, status);
}

// ---------------------------------------------------------------- locale / ctype<char>
// One "classic" locale: a locale object holds a pointer to this; use_facet returns the ctype<char> facet.
static uint32_t locale_imp[4];
static uint8_t ctype_id[8]; // std::ctype<char>::id (locale::id: once flag + index)
#define CT_A 0x100
#define CT_C 0x200
#define CT_D 0x400
#define CT_G 0x800
#define CT_L 0x1000
#define CT_P 0x2000
#define CT_S 0x4000
#define CT_U 0x8000
#define CT_X 0x10000
#define CT_B 0x20000
#define CT_R 0x40000
static uint32_t ctype_tab[256]; // Darwin _CTYPE_* masks (ctype_base on Apple)
static uint32_t vt_ctype[16];
static struct {
    const void *vptr;
    int32_t refs;
    const uint32_t *tab;
    uint8_t del;
} ctype_facet;
static int ct_toupper(void *f, int c) { return (c >= 'a' && c <= 'z') ? c - 32 : c; }
static int ct_tolower(void *f, int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static const char *ct_toupper_r(void *f, char *b, const char *e) {
    for (; b < e; b++)
        *b = ct_toupper(f, *b);
    return e;
}
static const char *ct_tolower_r(void *f, char *b, const char *e) {
    for (; b < e; b++)
        *b = ct_tolower(f, *b);
    return e;
}
static int ct_widen(void *f, int c) { return (char)c; }
static const char *ct_widen_r(void *f, const char *b, const char *e, char *d) {
    memcpy(d, b, e - b);
    return e;
}
static int ct_narrow(void *f, int c, int dfault) { return (char)c; }
static const char *ct_narrow_r(void *f, const char *b, const char *e, int dfault, char *d) {
    memcpy(d, b, e - b);
    return e;
}
static void *ct_dtor(void *f) { return f; }

static void *ios_getloc(void **ret, void *ios) {
    *ret = locale_imp;
    return ret;
}
static void *locale_dtor(void *l) { return l; }
static void *use_facet(void *loc, void *id) {
    if (id != ctype_id)
        l_warn("libc++: use_facet for an unknown facet id %p", id);
    return &ctype_facet;
}

// ---------------------------------------------------------------- ios_base / streams
enum { F_DEC = 0x2, F_HEX = 0x8, F_INTERNAL = 0x10, F_LEFT = 0x20, F_OCT = 0x40, F_SHOWBASE = 0x200,
       F_SHOWPOS = 0x800, F_SKIPWS = 0x1000, F_UPPER = 0x4000 };
enum { BADBIT = 1, EOFBIT = 2, FAILBIT = 4 };
typedef struct {
    const void *vptr;
    uint32_t fmtflags;
    int32_t precision, width;
    uint32_t rdstate, exceptions;
    void *rdbuf;
    void *loc;
    uint32_t rest[10];
    void *tie;   // basic_ios
    int32_t fill;
} ios_t;
_Static_assert(sizeof(ios_t) == 80, "basic_ios<char> layout");

static void *ios_init(ios_t *b, void *sb) {
    b->rdbuf = sb;
    b->rdstate = sb ? 0 : BADBIT;
    b->exceptions = 0;
    b->fmtflags = F_SKIPWS | F_DEC;
    b->width = 0;
    b->precision = 6;
    b->loc = locale_imp;
    memset(b->rest, 0, sizeof(b->rest));
    return b;
}
static void ios_clear(ios_t *b, uint32_t st) { b->rdstate = st | (b->rdbuf ? 0 : BADBIT); }
static void *basic_ios_dtor(void *b) { return b; }
static ios_t *ios_of(void *stream) {
    int32_t vbase = ((const int32_t *)*(void **)stream)[-3];
    return (ios_t *)((uint8_t *)stream + vbase);
}

typedef struct {
    const void **vptr;
    void *loc;
    char *eback, *gptr, *egptr, *pbase, *pptr, *epptr;
} sbuf;
#define SB_VCALL(sb, idx) ((void *)((sb)->vptr[idx]))
enum { VSB_IMBUE = 2, VSB_SETBUF, VSB_SEEKOFF, VSB_SEEKPOS, VSB_SYNC, VSB_SHOWMANYC, VSB_XSGETN, VSB_UNDERFLOW,
       VSB_UFLOW, VSB_PBACKFAIL, VSB_XSPUTN, VSB_OVERFLOW };

static int sb_sputn(sbuf *sb, const char *s, int n) {
    if (sb->pptr && sb->epptr - sb->pptr >= n) {
        memcpy(sb->pptr, s, n);
        sb->pptr += n;
        return n;
    }
    return (int)call_guest(SB_VCALL(sb, VSB_XSPUTN), (uint32_t)sb, (uint32_t)s, n, 0);
}
static int sb_sgetc(sbuf *sb) {
    if (sb->gptr && sb->gptr < sb->egptr)
        return (uint8_t)*sb->gptr;
    return (int)call_guest(SB_VCALL(sb, VSB_UNDERFLOW), (uint32_t)sb, 0, 0, 0);
}
static int sb_sbumpc(sbuf *sb) {
    if (sb->gptr && sb->gptr < sb->egptr)
        return (uint8_t)*sb->gptr++;
    return (int)call_guest(SB_VCALL(sb, VSB_UFLOW), (uint32_t)sb, 0, 0, 0);
}

// basic_streambuf<char> base implementations
static void *sb_ctor(sbuf *sb) {
    sb->vptr = (const void **)&vt_streambuf[2];
    sb->loc = locale_imp;
    sb->eback = sb->gptr = sb->egptr = sb->pbase = sb->pptr = sb->epptr = NULL;
    return sb;
}
static void *sb_dtor(sbuf *sb) { return sb; }
static void sb_imbue(sbuf *sb, void *loc) {}
static void *sb_setbuf(sbuf *sb, char *s, int n) { return sb; }
static void sb_seek_fail(uint8_t *ret) { // pos_type(off_type(-1)): {mbstate_t (128 bytes on Darwin), off_t}
    memset(ret, 0, 128);
    *(int64_t *)(ret + 128) = -1;
}
static void sb_seekoff(uint8_t *ret, sbuf *sb) { sb_seek_fail(ret); }
static void sb_seekpos(uint8_t *ret, sbuf *sb) { sb_seek_fail(ret); }
static int sb_sync(sbuf *sb) { return 0; }
static int sb_showmanyc(sbuf *sb) { return 0; }
static int sb_eof(sbuf *sb) { return -1; }
static int sb_eof1(sbuf *sb, int c) { return -1; }
static int sb_uflow(sbuf *sb) {
    if ((int)call_guest(SB_VCALL(sb, VSB_UNDERFLOW), (uint32_t)sb, 0, 0, 0) == -1)
        return -1;
    return (uint8_t)*sb->gptr++;
}
static int sb_xsgetn(sbuf *sb, char *s, int n) {
    int i = 0;
    while (i < n) {
        if (sb->gptr < sb->egptr) {
            int k = sb->egptr - sb->gptr < n - i ? sb->egptr - sb->gptr : n - i;
            memcpy(s + i, sb->gptr, k);
            sb->gptr += k;
            i += k;
        } else {
            int c = (int)call_guest(SB_VCALL(sb, VSB_UFLOW), (uint32_t)sb, 0, 0, 0);
            if (c == -1)
                break;
            s[i++] = (char)c;
        }
    }
    return i;
}
static int sb_xsputn(sbuf *sb, const char *s, int n) {
    int i = 0;
    while (i < n) {
        if (sb->pptr < sb->epptr) {
            int k = sb->epptr - sb->pptr < n - i ? sb->epptr - sb->pptr : n - i;
            memcpy(sb->pptr, s + i, k);
            sb->pptr += k;
            i += k;
        } else {
            if ((int)call_guest(SB_VCALL(sb, VSB_OVERFLOW), (uint32_t)sb, (uint8_t)s[i], 0, 0) == -1)
                break;
            i++;
        }
    }
    return i;
}

// sentries
typedef struct {
    uint8_t ok;
    void *os;
} osentry;
static void *osentry_ctor(osentry *se, void *os) {
    ios_t *b = ios_of(os);
    se->os = os;
    se->ok = b->rdstate == 0;
    if (!se->ok)
        b->rdstate |= FAILBIT;
    return se;
}
static void *osentry_dtor(osentry *se) { return se; }
static void *isentry_ctor(uint8_t *se, void *is, int noskipws) {
    ios_t *b = ios_of(is);
    *se = 0;
    if (b->rdstate == 0) {
        if (!noskipws && (b->fmtflags & F_SKIPWS)) {
            sbuf *sb = b->rdbuf;
            int c;
            while ((c = sb_sgetc(sb)) != -1 && (c == ' ' || (c >= '\t' && c <= '\r')))
                sb_sbumpc(sb);
            if (c == -1)
                b->rdstate |= EOFBIT | FAILBIT;
        }
        *se = b->rdstate == 0;
    } else
        b->rdstate |= FAILBIT;
    return se;
}
static void *istream_read(void *is, char *s, int n) {
    uint8_t ok;
    isentry_ctor(&ok, is, 1);
    ios_t *b = ios_of(is);
    int got = 0;
    if (ok) {
        got = (int)call_guest(SB_VCALL((sbuf *)b->rdbuf, VSB_XSGETN), (uint32_t)b->rdbuf, (uint32_t)s, n, 0);
        if (got != n)
            b->rdstate |= FAILBIT | EOFBIT;
    }
    ((int32_t *)is)[1] = got; // __gc_
    return is;
}
static void *os_put_int(void *os, uint32_t v, int is_signed) {
    osentry se;
    osentry_ctor(&se, os);
    if (!se.ok)
        return os;
    ios_t *b = ios_of(os);
    char num[40], out[80];
    uint32_t f = b->fmtflags;
    if (f & F_HEX)
        snprintf(num, sizeof(num), (f & F_SHOWBASE) ? ((f & F_UPPER) ? "0X%X" : "0x%x") : ((f & F_UPPER) ? "%X" : "%x"), v);
    else if (f & F_OCT)
        snprintf(num, sizeof(num), (f & F_SHOWBASE) ? "0%o" : "%o", v);
    else if (is_signed)
        snprintf(num, sizeof(num), (f & F_SHOWPOS) ? "%+d" : "%d", (int32_t)v);
    else
        snprintf(num, sizeof(num), "%u", v);
    int len = strlen(num), w = b->width > len && b->width < 79 ? b->width : len, pad = w - len;
    char fill = b->fill == -1 || !b->fill ? ' ' : (char)b->fill;
    if (f & F_LEFT) {
        memcpy(out, num, len);
        memset(out + len, fill, pad);
    } else {
        memset(out, fill, pad);
        memcpy(out + pad, num, len);
    }
    b->width = 0;
    if (sb_sputn(b->rdbuf, out, w) != w)
        b->rdstate |= BADBIT;
    return os;
}
static void *os_int(void *os, int v) { return os_put_int(os, (uint32_t)v, 1); }
static void *os_uint(void *os, uint32_t v) { return os_put_int(os, v, 0); }
static void *os_ushort(void *os, uint32_t v) { return os_put_int(os, v & 0xFFFF, 0); }
static void *stream_dtor(void *s) { return s; } // streams are never freed
static void *stream_dtor_vtt(void *s, void *vtt) { return s; }

// ---------------------------------------------------------------- threads, mutexes, clocks
static void mutex_lock(void *m) {
    IMP(f, int (*)(void *), "_pthread_mutex_lock");
    f(m);
}
static void mutex_unlock(void *m) {
    IMP(f, int (*)(void *), "_pthread_mutex_unlock");
    f(m);
}
static int mutex_try_lock(void *m) {
    IMP(f, int (*)(void *), "_pthread_mutex_trylock");
    return f(m) == 0;
}
static void *mutex_dtor(void *m) {
    IMP(f, int (*)(void *), "_pthread_mutex_destroy");
    f(m);
    return m;
}
static void *rmutex_ctor(void *m) {
    IMP(ai, int (*)(void *), "_pthread_mutexattr_init");
    IMP(st, int (*)(void *, int), "_pthread_mutexattr_settype");
    IMP(in, int (*)(void *, void *), "_pthread_mutex_init");
    uint32_t attr[4];
    ai(attr);
    st(attr, 2); // PTHREAD_MUTEX_RECURSIVE
    in(m, attr);
    return m;
}
static void cv_notify_all(void *c) {
    IMP(f, int (*)(void *), "_pthread_cond_broadcast");
    f(c);
}
static void cv_wait(void *c, void **lk) { // unique_lock<mutex>: {mutex*, bool owns}
    IMP(f, int (*)(void *, void *), "_pthread_cond_wait");
    f(c, lk[0]);
}
// __do_timed_wait(lk, time_point<system_clock, nanoseconds>): the 64-bit time in r2:r3
static void cv_timed_wait(void *c, void **lk, uint32_t lo, uint32_t hi) {
    IMP(f, int (*)(void *, void *, const int32_t *), "_pthread_cond_timedwait");
    int64_t ns = (int64_t)((uint64_t)hi << 32 | lo);
    int32_t ts[2] = {(int32_t)(ns / 1000000000), (int32_t)(ns % 1000000000)};
    f(c, lk[0], ts);
}
static void *cv_dtor(void *c) {
    IMP(f, int (*)(void *), "_pthread_cond_destroy");
    f(c);
    return c;
}
static void thread_join(uint32_t *t) {
    IMP(f, int (*)(uint32_t, void **), "_pthread_join");
    if (*t)
        f(*t, NULL);
    *t = 0;
}
static void *thread_dtor(uint32_t *t) {
    if (*t)
        l_warn("libc++: std::thread destroyed while joinable (std::terminate on iOS), ignored");
    return t;
}
static void *thread_struct_ctor(void **t) {
    *t = calloc(1, 64);
    return t;
}
static void *thread_struct_dtor(void **t) { return t; }
static uint32_t tls_key[2]; // __thread_specific_ptr<__thread_struct>: {pthread_key_t}
static void *thread_local_data(void) {
    if (!tls_key[1]) {
        IMP(f, int (*)(uint32_t *, void *), "_pthread_key_create");
        f(&tls_key[0], NULL);
        tls_key[1] = 1;
    }
    return tls_key;
}
static void sleep_for(const int64_t *ns) {
    IMP(f, int (*)(unsigned), "_usleep");
    if (*ns > 0)
        f((unsigned)(*ns / 1000));
}
static int64_t steady_now(void) { return (int64_t)sceKernelGetProcessTimeWide() * 1000; } // nanoseconds
static int64_t system_now(void) { // microseconds since 1970 (libc++ system_clock)
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}

// shared_ptr control block
typedef struct {
    const void **vptr;
    int32_t shared, weak;
} swc;
static void swc_release_weak(swc *c) {
    if (__sync_sub_and_fetch(&c->weak, 1) == -1)
        call_guest((void *)c->vptr[4], (uint32_t)c, 0, 0, 0); // __on_zero_shared_weak
}
static void *swc_get_deleter(swc *c, void *ti) { return NULL; }
static void *swc_dtor(swc *c) { return c; }

// ---------------------------------------------------------------- init (after macho_load: thunks exist)
static uintptr_t T(void *fn) { return macho_native_thunk(fn); }
static const void *ti_vt(const char *name) { return (const uint8_t *)imp_fn(name) + 8; }

void libcxx_init(void) {
    const void *cls = ti_vt("__ZTVN10__cxxabiv117__class_type_infoE"),
               *si = ti_vt("__ZTVN10__cxxabiv120__si_class_type_infoE");
    ti_exception = (ti_t){cls, "St9exception", NULL};
    ti_bad_alloc = (ti_t){si, "St9bad_alloc", &ti_exception};
    ti_logic_error = (ti_t){si, "St11logic_error", &ti_exception};
    ti_length_error = (ti_t){si, "St12length_error", &ti_logic_error};
    ti_istream = (ti_t){cls, "NSt3__113basic_istreamIcNS_11char_traitsIcEEEE", NULL};
    ti_ostream = (ti_t){cls, "NSt3__113basic_ostreamIcNS_11char_traitsIcEEEE", NULL};
    ti_iostream = (ti_t){cls, "NSt3__114basic_iostreamIcNS_11char_traitsIcEEEE", NULL};
    ti_streambuf = (ti_t){cls, "NSt3__115basic_streambufIcNS_11char_traitsIcEEEE", NULL};
    ti_shared_count = (ti_t){cls, "NSt3__114__shared_countE", NULL};
    ti_shared_weak = (ti_t){si, "NSt3__119__shared_weak_countE", &ti_shared_count};
    ti_pkc = (ti_t){&pointer_type_info_vt[2], "PKc", NULL};

    uint32_t *v = vt_logic_error; // {offset to top, typeinfo, D1, D0, what}
    v[0] = 0, v[1] = (uint32_t)&ti_logic_error, v[2] = T(exc_dtor), v[3] = T(exc_dtor), v[4] = T(logic_what);
    v = vt_length_error;
    v[0] = 0, v[1] = (uint32_t)&ti_length_error, v[2] = T(exc_dtor), v[3] = T(exc_dtor), v[4] = T(logic_what);

    v = vt_streambuf;
    v[0] = 0, v[1] = (uint32_t)&ti_streambuf;
    v[2] = T(sb_dtor), v[3] = T(sb_dtor), v[2 + VSB_IMBUE] = T(sb_imbue), v[2 + VSB_SETBUF] = T(sb_setbuf);
    v[2 + VSB_SEEKOFF] = T(sb_seekoff), v[2 + VSB_SEEKPOS] = T(sb_seekpos), v[2 + VSB_SYNC] = T(sb_sync);
    v[2 + VSB_SHOWMANYC] = T(sb_showmanyc), v[2 + VSB_XSGETN] = T(sb_xsgetn);
    v[2 + VSB_UNDERFLOW] = T(sb_eof), v[2 + VSB_UFLOW] = T(sb_uflow), v[2 + VSB_PBACKFAIL] = T(sb_eof1);
    v[2 + VSB_XSPUTN] = T(sb_xsputn), v[2 + VSB_OVERFLOW] = T(sb_eof1);

    // ctype<char> (a locale::facet, i.e. a __shared_count): {D1, D0, __on_zero_shared, toupper, toupper(range),
    // tolower, tolower(range), widen, widen(range), narrow, narrow(range)} - widen is vtable + 28 in the game
    v = vt_ctype;
    v[0] = 0, v[1] = 0, v[2] = T(ct_dtor), v[3] = T(ct_dtor), v[4] = T(ct_dtor), v[5] = T(ct_toupper);
    v[6] = T(ct_toupper_r), v[7] = T(ct_tolower), v[8] = T(ct_tolower_r), v[9] = T(ct_widen), v[10] = T(ct_widen_r);
    v[11] = T(ct_narrow), v[12] = T(ct_narrow_r);
    for (int c = 0; c < 128; c++) {
        uint32_t m = 0;
        if (c < 32 || c == 127)
            m |= CT_C;
        if (c == ' ' || (c >= '\t' && c <= '\r'))
            m |= CT_S;
        if (c == ' ' || c == '\t')
            m |= CT_B;
        if (c >= 32 && c < 127)
            m |= CT_R;
        if (c > 32 && c < 127)
            m |= CT_G;
        if (c >= '0' && c <= '9')
            m |= CT_D | CT_X;
        if ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))
            m |= CT_X;
        if (c >= 'a' && c <= 'z')
            m |= CT_L | CT_A;
        if (c >= 'A' && c <= 'Z')
            m |= CT_U | CT_A;
        if ((m & CT_G) && !(m & (CT_A | CT_D)))
            m |= CT_P;
        ctype_tab[c] = m;
    }
    ctype_facet.vptr = &vt_ctype[2];
    ctype_facet.refs = 1;
    ctype_facet.tab = ctype_tab;
    locale_imp[0] = 1;
}

#define STRB "St3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE"
#undef F
#undef V
#undef A
#define F(name, fn) {name, (uintptr_t)(fn), 0}
#define V(name, var) {name, (uintptr_t)&(var), 1}
#define A(name, arr) {name, (uintptr_t)(arr), 1}
const import_entry libcxx_imports[] = {
    // std::string
    F("__ZNK" STRB "7compareEPKc", str_compare_cstr),
    F("__ZNK" STRB "7compareEmmPKcm", str_compare_sub),
    F("__ZN" STRB "5eraseEmm", str_erase), F("__ZN" STRB "6appendEPKc", str_append_cstr),
    F("__ZN" STRB "6appendEPKcm", str_append_n), F("__ZN" STRB "6assignEPKc", str_assign_cstr),
    F("__ZN" STRB "6insertEmPKc", str_insert), F("__ZN" STRB "6resizeEmc", str_resize),
    F("__ZN" STRB "7reserveEm", str_reserve), F("__ZN" STRB "9__grow_byEmmmmmm", str_grow_by),
    F("__ZN" STRB "9push_backEc", str_push_back), F("__ZN" STRB "C1ERKS5_", str_copy_ctor),
    F("__ZN" STRB "C2ERKS5_", str_copy_ctor), F("__ZN" STRB "C1ERKS5_mmRKS4_", str_substr_ctor),
    F("__ZN" STRB "D1Ev", str_dtor), F("__ZN" STRB "D2Ev", str_dtor), F("__ZN" STRB "aSERKS5_", str_assign_str),
    F("__ZN" STRB "aSEc", str_assign_char),
    F("__ZNSt3__1plIcNS_11char_traitsIcEENS_9allocatorIcEEEENS_12basic_stringIT_T0_T1_EEPKS6_RKS9_",
      str_plus_cstr_str),
    F("__ZNKSt3__121__basic_string_commonILb1EE20__throw_length_errorEv", str_throw_length),
    F("__ZNKSt3__120__vector_base_commonILb1EE20__throw_length_errorEv", vec_throw_length),
    F("__ZNKSt3__120__vector_base_commonILb1EE20__throw_out_of_rangeEv", vec_throw_range),
    // exceptions / RTTI
    F("__ZNKSt9exception4whatEv", exc_what), F("__ZNSt9exceptionD2Ev", exc_dtor),
    F("__ZNSt9exceptionD1Ev", exc_dtor), F("__ZNSt11logic_errorC2EPKc", logic_ctor),
    F("__ZNSt12length_errorD1Ev", exc_dtor), A("__ZTVSt12length_error", vt_length_error),
    V("__ZTISt9exception", ti_exception), V("__ZTISt9bad_alloc", ti_bad_alloc),
    V("__ZTISt12length_error", ti_length_error), V("__ZTIPKc", ti_pkc),
    A("__ZTVN10__cxxabiv119__pointer_type_infoE", pointer_type_info_vt),
    V("__ZTINSt3__113basic_istreamIcNS_11char_traitsIcEEEE", ti_istream),
    V("__ZTINSt3__113basic_ostreamIcNS_11char_traitsIcEEEE", ti_ostream),
    V("__ZTINSt3__114basic_iostreamIcNS_11char_traitsIcEEEE", ti_iostream),
    V("__ZTINSt3__115basic_streambufIcNS_11char_traitsIcEEEE", ti_streambuf),
    V("__ZTINSt3__119__shared_weak_countE", ti_shared_weak),
    F("__ZNSt3__120__throw_system_errorEiPKc", throw_system_error), F("__ZSt13get_terminatev", get_terminate),
    F("__ZSt13set_terminatePFvvE", set_terminate), F("__ZSt9terminatev", cxx_terminate),
    A("__ZSt7nothrow", std_nothrow), F("__ZnwmRKSt9nothrow_t", new_nothrow),
    F("__ZnamRKSt9nothrow_t", new_nothrow), F("___cxa_current_exception_type", cxa_current_exception_type),
    F("___cxa_free_exception", cxa_free_exception), F("___cxa_demangle", cxa_demangle),
    // locale
    F("__ZNKSt3__16locale9use_facetERNS0_2idE", use_facet), F("__ZNKSt3__18ios_base6getlocEv", ios_getloc),
    F("__ZNSt3__16localeD1Ev", locale_dtor), A("__ZNSt3__15ctypeIcE2idE", ctype_id),
    // ios / streams
    F("__ZNSt3__18ios_base4initEPv", ios_init), F("__ZNSt3__18ios_base5clearEj", ios_clear),
    F("__ZNSt3__19basic_iosIcNS_11char_traitsIcEEED2Ev", basic_ios_dtor),
    F("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE4readEPci", istream_read),
    F("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6sentryC1ERS3_b", isentry_ctor),
    F("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE6sentryC1ERS3_", osentry_ctor),
    F("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE6sentryD1Ev", osentry_dtor),
    F("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEi", os_int),
    F("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEj", os_uint),
    F("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEt", os_ushort),
    F("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEED0Ev", stream_dtor),
    F("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEED1Ev", stream_dtor),
    F("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEED2Ev", stream_dtor_vtt),
    F("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEED0Ev", stream_dtor),
    F("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEED1Ev", stream_dtor),
    F("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEED2Ev", stream_dtor_vtt),
    F("__ZNSt3__114basic_iostreamIcNS_11char_traitsIcEEED0Ev", stream_dtor),
    F("__ZNSt3__114basic_iostreamIcNS_11char_traitsIcEEED1Ev", stream_dtor),
    F("__ZNSt3__114basic_iostreamIcNS_11char_traitsIcEEED2Ev", stream_dtor_vtt),
    F("__ZThn8_NSt3__114basic_iostreamIcNS_11char_traitsIcEEED0Ev", stream_dtor),
    F("__ZThn8_NSt3__114basic_iostreamIcNS_11char_traitsIcEEED1Ev", stream_dtor),
    F("__ZTv0_n12_NSt3__113basic_istreamIcNS_11char_traitsIcEEED0Ev", stream_dtor),
    F("__ZTv0_n12_NSt3__113basic_istreamIcNS_11char_traitsIcEEED1Ev", stream_dtor),
    F("__ZTv0_n12_NSt3__113basic_ostreamIcNS_11char_traitsIcEEED0Ev", stream_dtor),
    F("__ZTv0_n12_NSt3__113basic_ostreamIcNS_11char_traitsIcEEED1Ev", stream_dtor),
    F("__ZTv0_n12_NSt3__114basic_iostreamIcNS_11char_traitsIcEEED0Ev", stream_dtor),
    F("__ZTv0_n12_NSt3__114basic_iostreamIcNS_11char_traitsIcEEED1Ev", stream_dtor),
    F("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE4syncEv", sb_sync),
    F("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE5imbueERKNS_6localeE", sb_imbue),
    F("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE5uflowEv", sb_uflow),
    F("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE6setbufEPci", sb_setbuf),
    F("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE6xsgetnEPci", sb_xsgetn),
    F("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE6xsputnEPKci", sb_xsputn),
    F("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE9showmanycEv", sb_showmanyc),
    F("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE9underflowEv", sb_eof),
    F("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE9pbackfailEi", sb_eof1),
    F("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE8overflowEi", sb_eof1),
    F("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEEC2Ev", sb_ctor),
    F("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEED2Ev", sb_dtor),
    F("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEED1Ev", sb_dtor),
    F("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEED0Ev", sb_dtor),
    // threads
    F("__ZNSt3__15mutex4lockEv", mutex_lock), F("__ZNSt3__15mutex6unlockEv", mutex_unlock),
    F("__ZNSt3__15mutex8try_lockEv", mutex_try_lock), F("__ZNSt3__15mutexD1Ev", mutex_dtor),
    F("__ZNSt3__115recursive_mutexC1Ev", rmutex_ctor), F("__ZNSt3__115recursive_mutexD1Ev", mutex_dtor),
    F("__ZNSt3__115recursive_mutex4lockEv", mutex_lock), F("__ZNSt3__115recursive_mutex6unlockEv", mutex_unlock),
    F("__ZNSt3__115recursive_mutex8try_lockEv", mutex_try_lock),
    F("__ZNSt3__118condition_variable10notify_allEv", cv_notify_all),
    F("__ZNSt3__118condition_variable4waitERNS_11unique_lockINS_5mutexEEE", cv_wait),
    F("__ZNSt3__118condition_variable15__do_timed_waitERNS_11unique_lockINS_5mutexEEENS_6chrono10time_pointINS5_"
      "12system_clockENS5_8durationIxNS_5ratioILx1ELx1000000000EEEEEEE",
      cv_timed_wait),
    F("__ZNSt3__118condition_variableD1Ev", cv_dtor), F("__ZNSt3__16thread4joinEv", thread_join),
    F("__ZNSt3__16threadD1Ev", thread_dtor), F("__ZNSt3__115__thread_structC1Ev", thread_struct_ctor),
    F("__ZNSt3__115__thread_structD1Ev", thread_struct_dtor),
    F("__ZNSt3__119__thread_local_dataEv", thread_local_data),
    F("__ZNSt3__111this_thread9sleep_forERKNS_6chrono8durationIxNS_5ratioILx1ELx1000000000EEEEE", sleep_for),
    F("__ZNSt3__16chrono12steady_clock3nowEv", steady_now), F("__ZNSt3__16chrono12system_clock3nowEv", system_now),
    // shared_ptr
    F("__ZNSt3__119__shared_weak_count14__release_weakEv", swc_release_weak),
    F("__ZNKSt3__119__shared_weak_count13__get_deleterERKSt9type_info", swc_get_deleter),
    F("__ZNSt3__119__shared_weak_countD2Ev", swc_dtor),
};
const int libcxx_imports_count = sizeof(libcxx_imports) / sizeof(libcxx_imports[0]);
