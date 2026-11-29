/**
 * @file cxx.c
 * @brief Guest C++ runtime pieces imported from libstdc++/libgcc: operator new/delete, RTTI, dynamic_cast,
 *        exception entry points, plus a few leftover libc imports.
 * @details The game links against iOS libstdc++ (SjLj exceptions). Only BinPack::getNode throws; if that
 *          ever happens the throw is logged with its type and the loader stops (no unwinder yet).
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "darwin_printf.h"
#include "imports.h"
#include "log.h"
#include "macho.h"
#include <psp2/kernel/threadmgr.h>

// ---------------------------------------------------------------- operator new / delete

static void *cxx_new(size_t n) {
    // zeroed: iOS hands out fresh (zero) pages for most allocations and game code ends up relying on it
    void *p = calloc(1, (((n ? n : 1) + 15) & ~(size_t)15)); // iOS 16-byte malloc quantum (see darwin.c)
    extern void own_record(void *, uint32_t, uint32_t);
    own_record(p, (uint32_t)__builtin_return_address(0), n);
    if (!p)
        fatal_error("operator new(%u): out of memory", (unsigned)n);
    return p;
}
int d_free_check(void *p); // darwin.c
static void cxx_delete(void *p) {
    extern void guest_free(void *);
    guest_free(p);
}

// ---------------------------------------------------------------- RTTI (Itanium ABI)

// vtables of the typeinfo classes: guest typeinfo objects point 8 bytes into them (extern reloc addend).
static uint32_t class_type_info_vt[8], si_class_type_info_vt[8], vmi_class_type_info_vt[8],
    fundamental_type_info_vt[8];

typedef struct type_info {
    const void *vptr;
    const char *name;
    const struct type_info *base; // only for __si_class_type_info
} type_info;

static const type_info ti_int = {&fundamental_type_info_vt[2], "i", NULL};

static int ti_is_si(const type_info *t) { return t->vptr == &si_class_type_info_vt[2]; }
static int ti_is_vmi(const type_info *t) { return t->vptr == &vmi_class_type_info_vt[2]; }

static int ti_eq(const type_info *a, const type_info *b) {
    return a == b || (a && b && a->name && b->name && !strcmp(a->name, b->name));
}

// __vmi_class_type_info (multiple / virtual inheritance): {vptr, name, flags, base_count,
// {base type, offset_flags}[base_count]}; offset_flags >> 8 = offset (or vtable offset of the virtual base
// offset when bit 0 is set).
typedef struct {
    const void *vptr;
    const char *name;
    uint32_t flags, base_count;
    struct {
        const type_info *base;
        int32_t offset_flags;
    } bases[];
} vmi_type_info;

// Finds dst among t and its bases; obj is the address of the t subobject (NULL: only test the type).
static int ti_find(const type_info *t, const type_info *dst, const char *obj, const char **out, int depth) {
    if (!t || depth > 32)
        return 0;
    if (ti_eq(t, dst)) {
        if (out)
            *out = obj;
        return 1;
    }
    if (ti_is_si(t))
        return ti_find(t->base, dst, obj, out, depth + 1);
    if (ti_is_vmi(t)) {
        const vmi_type_info *v = (const vmi_type_info *)t;
        for (uint32_t i = 0; i < v->base_count && i < 64; i++) {
            int32_t of = v->bases[i].offset_flags, off = of >> 8;
            const char *sub = NULL;
            if (obj)
                sub = (of & 1) ? obj + *(const int32_t *)(*(const char *const *)obj + off) : obj + off;
            if (ti_find(v->bases[i].base, dst, sub, out, depth + 1))
                return 1;
        }
    }
    return 0;
}

// void *__dynamic_cast(const void *src, const type_info *src_type, const type_info *dst_type, ptrdiff_t hint)
// Walks from the dynamic type to the bases (single, multiple and virtual inheritance; access is not checked).
static void *cxx_dynamic_cast(const void *src, const type_info *src_type, const type_info *dst_type, int hint) {
    if (!src)
        return NULL;
    const int32_t *vptr = *(const int32_t *const *)src;
    int32_t offset_to_top = vptr[-2];
    const type_info *dyn = (const type_info *)vptr[-1];
    const char *whole = (const char *)src + offset_to_top;
    const char *found = NULL;
    return ti_find(dyn, dst_type, whole, &found, 0) ? (void *)found : NULL;
}

// ---------------------------------------------------------------- exceptions (GCC SjLj, as on iOS ARMv7)

typedef struct {
    const type_info *type;
    void *dtor;
} exc_header;

// Function context registered by every guest function with EH regions (see -[EAGLView initWithCoder:]).
typedef struct sjlj_fc {
    struct sjlj_fc *prev;  // 0
    int call_site;         // 4: -1 none, 0 terminate, >0 call-site index
    uint32_t data[4];      // 8: data[0] = exception object, data[1] = handler switch value
    void *personality;     // 24
    const uint8_t *lsda;   // 28
    uint32_t jbuf[5];      // 32: [0] r7, [1] resume pc (|1), [2] sp
} sjlj_fc;

extern void sjlj_jump(uint32_t r7, uint32_t sp, uint32_t pc) __attribute__((noreturn));

#define MAX_EH_THREADS 32
// Exception in flight, per thread (two threads may be unwinding at the same time).
typedef struct {
    void *obj;
    const type_info *type;
    sjlj_fc *handler;
} eh_state;
static eh_state eh_states[MAX_EH_THREADS];
static struct {
    SceUID tid;
    sjlj_fc *head;
} eh_threads[MAX_EH_THREADS];

// Per-thread list heads. A slot is claimed atomically: two threads starting together must never share one,
// or a throw in one thread unwinds into the other's frames and runs its landing pad on the wrong stack
// (NFS Shift 2: the music thread's stack was overwritten while it slept). Slots are released when a guest
// thread ends (cxx_thread_exit), since games create many short-lived threads.
static int eh_slot(void) {
    SceUID tid = sceKernelGetThreadId();
    for (int i = 0; i < MAX_EH_THREADS; i++)
        if (eh_threads[i].tid == tid)
            return i;
    for (int i = 0; i < MAX_EH_THREADS; i++)
        if (__sync_bool_compare_and_swap(&eh_threads[i].tid, 0, tid)) {
            eh_threads[i].head = NULL;
            return i;
        }
    fatal_error("SjLj: too many threads");
}
static sjlj_fc **fc_head(void) { return &eh_threads[eh_slot()].head; }
#define cur_exc (eh_states[eh_slot()])
void cxx_thread_exit(void) {
    SceUID tid = sceKernelGetThreadId();
    for (int i = 0; i < MAX_EH_THREADS; i++)
        if (eh_threads[i].tid == tid) {
            eh_threads[i].head = NULL;
            memset(&eh_states[i], 0, sizeof(eh_states[i]));
            __sync_synchronize();
            eh_threads[i].tid = 0;
        }
}
static void sjlj_register(sjlj_fc *fc) {
    sjlj_fc **h = fc_head();
    fc->prev = *h;
    *h = fc;
}
static void sjlj_unregister(sjlj_fc *fc) { *fc_head() = fc->prev; }


// Currently propagating exception (one per thread would be ideal; the game throws rarely)

static const uint8_t *read_uleb(const uint8_t *p, uint32_t *v) {
    uint32_t r = 0, shift = 0;
    uint8_t c;
    do {
        c = *p++;
        r |= (uint32_t)(c & 0x7F) << shift;
        shift += 7;
    } while (c & 0x80);
    *v = r;
    return p;
}
static const uint8_t *read_sleb(const uint8_t *p, int32_t *v) {
    int32_t r = 0, shift = 0;
    uint8_t c;
    do {
        c = *p++;
        r |= (int32_t)(c & 0x7F) << shift;
        shift += 7;
    } while (c & 0x80);
    if (shift < 32 && (c & 0x40))
        r |= -(1 << shift);
    *v = r;
    return p;
}

// Type table entry `filter` (DW_EH_PE encodings used by Apple GCC: 0x9b = indirect|pcrel|sdata4, 0x00 absptr)
static const type_info *read_type(const uint8_t *tt, uint8_t enc, int filter) {
    const uint8_t *e = tt - filter * 4;
    uint32_t v;
    memcpy(&v, e, 4);
    uintptr_t ptr = v;
    if ((enc & 0x70) == 0x10) // pcrel
        ptr = (uintptr_t)e + (int32_t)v;
    if (!v && (enc & 0x70) == 0x10)
        return NULL;
    if (enc & 0x80) // indirect
        ptr = *(uintptr_t *)ptr;
    return (const type_info *)ptr;
}

static int type_matches(const type_info *catch_type, const type_info *thrown) {
    if (!catch_type)
        return 1; // catch (...)
    return ti_find(thrown, catch_type, NULL, NULL, 0);
}

enum { EH_NONE, EH_CLEANUP, EH_HANDLER };

// Decides what the frame does with the exception: nothing, run a cleanup, or catch it.
static int eh_analyze(sjlj_fc *fc, const type_info *thrown, uint32_t *landing, int *selector) {
    if (fc->call_site < 0 || !fc->lsda)
        return EH_NONE;
    if (fc->call_site == 0)
        fatal_error("SjLj: exception reached a terminate region");
    const uint8_t *p = fc->lsda;
    uint8_t lpenc = *p++;
    if (lpenc != 0xFF)
        p += 4; // LPStart (unused with SjLj)
    uint8_t ttenc = *p++;
    const uint8_t *tt = NULL;
    if (ttenc != 0xFF) {
        uint32_t off;
        p = read_uleb(p, &off);
        tt = p + off;
    }
    p++; // call-site encoding: SjLj always uses uleb128
    uint32_t cslen;
    p = read_uleb(p, &cslen);
    const uint8_t *actions = p + cslen;
    uint32_t cs_lp = 0, cs_action = 0;
    for (int i = fc->call_site; i > 0; i--) {
        p = read_uleb(p, &cs_lp);
        p = read_uleb(p, &cs_action);
    }
    *landing = cs_lp + 1;
    *selector = 0;
    if (!cs_action)
        return EH_CLEANUP;
    const uint8_t *ar = actions + cs_action - 1;
    int saw_cleanup = 0;
    for (;;) {
        int32_t filter, disp;
        const uint8_t *dp = read_sleb(ar, &filter);
        read_sleb(dp, &disp);
        if (filter == 0)
            saw_cleanup = 1;
        else if (filter > 0 && tt && type_matches(read_type(tt, ttenc, filter), thrown)) {
            *selector = filter;
            return EH_HANDLER;
        }
        if (!disp)
            break;
        ar = dp + disp;
    }
    return saw_cleanup ? EH_CLEANUP : EH_NONE;
}

// Phase 2: transfer control to the first frame that has a cleanup or is the handler.
static void __attribute__((noreturn)) eh_unwind(sjlj_fc *start) {
    for (sjlj_fc *fc = start; fc; fc = fc->prev) {
        uint32_t landing;
        int selector;
        int what = eh_analyze(fc, cur_exc.type, &landing, &selector);
        if (what == EH_NONE || (what == EH_HANDLER && fc != cur_exc.handler))
            continue;
        if (fc == cur_exc.handler && what == EH_HANDLER)
            l_debug("C++ exception caught (selector %d)", selector);
        *fc_head() = fc;
        fc->data[0] = (uint32_t)cur_exc.obj;
        fc->data[1] = fc == cur_exc.handler ? selector : 0;
        fc->call_site = landing - 1;
        uint32_t here = (uint32_t)__builtin_frame_address(0);
        if (fc->jbuf[2] < here || fc->jbuf[2] - here > 4u << 20)
            fatal_error("SjLj: thread 0x%08X would jump to sp 0x%08X (own sp 0x%08X), fc %p", sceKernelGetThreadId(),
                        (unsigned)fc->jbuf[2], (unsigned)here, fc);
        sjlj_jump(fc->jbuf[0], fc->jbuf[2], fc->jbuf[1] | 1);
    }
    fatal_error("SjLj: unwinding ran past the last frame");
}

static void *cxa_allocate_exception(size_t n) {
    exc_header *h = calloc(1, sizeof(exc_header) + n);
    return h + 1;
}
static void cxa_throw(void *obj, const type_info *type, void *dtor) {
    const char *name = type && type->name ? type->name : "?";
    if (!strcmp(name, "i"))
        l_debug("guest C++ throw (int %d)", *(int *)obj);
    else
        l_debug("guest C++ throw (%s)", name);
    ((exc_header *)obj - 1)->type = type;
    ((exc_header *)obj - 1)->dtor = dtor;
    cur_exc.obj = obj;
    cur_exc.type = type;
    cur_exc.handler = NULL;
    // Phase 1: find a catching frame
    for (sjlj_fc *fc = *fc_head(); fc; fc = fc->prev) {
        uint32_t landing;
        int selector;
        if (eh_analyze(fc, type, &landing, &selector) == EH_HANDLER) {
            cur_exc.handler = fc;
            break;
        }
    }
    if (!cur_exc.handler)
        fatal_error("uncaught guest C++ exception (%s)", name);
    eh_unwind(*fc_head());
}
// Called at the end of a cleanup landing pad (which first set its call_site to -1).
static void sjlj_resume(void *exc) { eh_unwind(*fc_head()); }
static void *cxa_begin_catch(void *obj) { return obj; }
static void cxa_end_catch(void) {}
static void cxa_call_unexpected(void *obj) { fatal_error("__cxa_call_unexpected"); }
static int gxx_personality_sj0(int version, int actions, uint64_t cls, void *exc, void *ctx) {
    fatal_error("__gxx_personality_sj0 called directly");
}

// ---------------------------------------------------------------- misc libc

static int d_printf(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    words w = {&ap, NULL};
    int r = darwin_vformat(buf, sizeof(buf), fmt, &w);
    va_end(ap);
    size_t n = strlen(buf);
    if (n && buf[n - 1] == '\n')
        buf[n - 1] = 0;
    l_info("printf: %s", buf);
    return r;
}
static int d_inet_aton(const char *cp, void *addr) { return 0; }

#define F(name, fn) {"_" #name, (uintptr_t)(fn), 0}
#define V(name, ptr) {"_" #name, (uintptr_t)(ptr), 1}

const import_entry cxx_imports[] = {
    F(_Znwm, cxx_new), F(_Znam, cxx_new), F(_ZdlPv, cxx_delete), F(_ZdaPv, cxx_delete),
    F(__dynamic_cast, cxx_dynamic_cast),
    V(_ZTVN10__cxxabiv117__class_type_infoE, class_type_info_vt),
    V(_ZTVN10__cxxabiv120__si_class_type_infoE, si_class_type_info_vt),
    V(_ZTVN10__cxxabiv121__vmi_class_type_infoE, vmi_class_type_info_vt),
    V(_ZTVN10__cxxabiv123__fundamental_type_infoE, fundamental_type_info_vt),
    V(_ZTIi, &ti_int),
    F(__cxa_allocate_exception, cxa_allocate_exception), F(__cxa_throw, cxa_throw),
    F(__cxa_begin_catch, cxa_begin_catch), F(__cxa_end_catch, cxa_end_catch),
    F(__cxa_call_unexpected, cxa_call_unexpected), F(__gxx_personality_sj0, gxx_personality_sj0),
    // raw entries: called on entry / exit of every guest function with cleanups (~2000 times per frame in NBA JAM)
    {"__Unwind_SjLj_Register", (uintptr_t)sjlj_register, 1}, {"__Unwind_SjLj_Unregister", (uintptr_t)sjlj_unregister, 1},
    F(_Unwind_SjLj_Resume, sjlj_resume),
    F(printf, d_printf), F(inet_aton, d_inet_aton),
};
const int cxx_imports_count = sizeof(cxx_imports) / sizeof(cxx_imports[0]);
