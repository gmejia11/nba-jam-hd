/**
 * @file gcd_blocks.c
 * @brief Blocks runtime, ARC entry points and Grand Central Dispatch for iOS 5+ games.
 * @details
 *  - Blocks (libclosure ABI, 32-bit): _Block_copy moves stack blocks to the heap (calling their copy helper),
 *    _Block_object_assign copies captured blocks and __block variables. Nothing is ever freed: like the rest of
 *    this runtime (retain/release are no-ops), memory of objects is leaked on purpose.
 *  - ARC: objc_retain / release / autorelease / storeStrong / weak references, as plain pointer operations.
 *  - GCD: main queue = FIFO run by the UIKit loop (gcd_run_main_queue, same place as performSelectorOnMainThread);
 *    every other queue = one serial worker thread (games use background queues for loading / saving / network).
 *    dispatch_sync and dispatch_once run inline. Groups count pending work. Semaphores use sceKernel semaphores.
 *    Timer sources fire on the main loop.
 *  The table is looked up before the others (imports.c): it replaces the older stubs.
 */
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/cpu.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "gles.h"
#include "imports.h"
#include "log.h"
#include "macho.h"
#include "objc_rt.h"

// ---------------------------------------------------------------- blocks
#define BLOCK_NEEDS_FREE (1 << 24)
#define BLOCK_HAS_COPY_DISPOSE (1 << 25)
#define BLOCK_IS_GLOBAL (1 << 28)

typedef struct {
    void *isa;
    int32_t flags, reserved;
    void *invoke;
    struct {
        uint32_t reserved, size;
        void *copy, *dispose;
    } *descriptor;
} block_layout;

typedef struct byref {
    void *isa;
    struct byref *forwarding;
    int32_t flags, size;
    void *keep, *destroy;
} byref_layout;

uint8_t gcd_NSConcreteGlobalBlock[32], gcd_NSConcreteMallocBlock[32], gcd_NSConcreteStackBlock[32];

void *gcd_block_copy(void *p) {
    block_layout *b = p;
    if (!b || (b->flags & (BLOCK_IS_GLOBAL | BLOCK_NEEDS_FREE)))
        return b; // global or already on the heap
    block_layout *h = malloc(b->descriptor->size);
    memcpy(h, b, b->descriptor->size);
    h->isa = gcd_NSConcreteMallocBlock;
    h->flags = (h->flags & ~0xFFFF) | BLOCK_NEEDS_FREE | 2;
    if (b->flags & BLOCK_HAS_COPY_DISPOSE)
        call_guest(b->descriptor->copy, (uint32_t)h, (uint32_t)b, 0, 0);
    return h;
}
static void block_release(void *p) {}

#define BLOCK_FIELD_IS_OBJECT 3
#define BLOCK_FIELD_IS_BLOCK 7
#define BLOCK_FIELD_IS_BYREF 8
#define BLOCK_FIELD_IS_WEAK 16
#define BLOCK_BYREF_CALLER 128

static void block_object_assign(void **dst, void *obj, int flags) {
    if ((flags & BLOCK_FIELD_IS_BYREF) == BLOCK_FIELD_IS_BYREF && !(flags & BLOCK_BYREF_CALLER)) {
        byref_layout *src = obj;
        if (src->forwarding != src || (src->flags & BLOCK_NEEDS_FREE)) { // already moved
            *dst = src->forwarding;
            return;
        }
        byref_layout *c = malloc(src->size);
        memcpy(c, src, src->size);
        c->flags |= BLOCK_NEEDS_FREE | 2;
        c->forwarding = c;
        src->forwarding = c;
        if (src->flags & BLOCK_HAS_COPY_DISPOSE)
            call_guest(src->keep, (uint32_t)c, (uint32_t)src, 0, 0);
        *dst = c;
        return;
    }
    if ((flags & BLOCK_FIELD_IS_BLOCK) == BLOCK_FIELD_IS_BLOCK && !(flags & BLOCK_BYREF_CALLER)) {
        *dst = gcd_block_copy(obj);
        return;
    }
    *dst = obj; // objects (retain is a no-op), weak references, caller-side copies
}
static void block_object_dispose(void *obj, int flags) {}

static void block_invoke(void *b) { call_guest(((block_layout *)b)->invoke, (uint32_t)b, 0, 0, 0); }

// Blocks are Objective-C objects: games send them copy / retain / release. Their isa (_NSConcrete*Block) must be
// real classes (a zeroed block crashed the console in class_lookup; Vita3K reads address 0 without faulting).
static id blk_copy(id b, SEL s) { return (id)gcd_block_copy(b); }
static id blk_self(id b, SEL s) { return b; }
static void blk_void(id b, SEL s) {}
static void blk_invoke(id b, SEL s) { block_invoke(b); }
static const host_method block_i[] = {{"copy", blk_copy},       {"copyWithZone:", blk_copy}, {"retain", blk_self},
                                      {"autorelease", blk_self}, {"release", blk_void},      {"invoke", blk_invoke},
                                      {NULL, NULL}};
const host_class_def gcd_classes[] = {
    {"NSBlock", "NSObject", 20, block_i, NULL},
    {"__NSStackBlock__", "NSBlock", 20, NULL, NULL},
    {"__NSMallocBlock__", "NSBlock", 20, NULL, NULL},
    {"__NSGlobalBlock__", "NSBlock", 20, NULL, NULL},
    {NULL, NULL, 0, NULL, NULL}};
/** After objc_rt_init_host: the _NSConcrete*Block symbols become copies of the block class objects. */
void gcd_init_classes(void) {
    static const struct {
        uint8_t *dst;
        const char *name;
    } m[] = {{gcd_NSConcreteStackBlock, "__NSStackBlock__"},
             {gcd_NSConcreteMallocBlock, "__NSMallocBlock__"},
             {gcd_NSConcreteGlobalBlock, "__NSGlobalBlock__"}};
    for (int i = 0; i < 3; i++) {
        objc_class *c = objc_getClass(m[i].name);
        if (c)
            memcpy(m[i].dst, c, sizeof(objc_class));
        else
            l_error("gcd: block class %s missing", m[i].name);
    }
}

// ---------------------------------------------------------------- ARC / runtime extras
static id arc_retain(id o) { return o; }
static void arc_release(id o) {}
static id arc_storeStrong(id *loc, id o) { return *loc = o; }
static id arc_storeWeak(id *loc, id o) { return *loc = o; }
static id arc_initWeak(id *loc, id o) { return *loc = o; }
static id arc_loadWeak(id *loc) { return *loc; }
static void arc_destroyWeak(id *loc) { *loc = NULL; }
static void arc_copyWeak(id *to, id *from) { *to = *from; }
static void arc_moveWeak(id *to, id *from) { *to = *from, *from = NULL; }
static void *arc_retainBlock(void *b) { return gcd_block_copy(b); }
static id arc_alloc(objc_class *c) { return c ? (id)msg((id)c, "alloc") : NULL; }
static id arc_allocWithZone(objc_class *c) { return c ? (id)msg((id)c, "allocWithZone:") : NULL; }
static id arc_alloc_init(objc_class *c) { return c ? (id)msg((id)msg((id)c, "alloc"), "init") : NULL; }
static id arc_opt_new(objc_class *c) { return c ? (id)msg((id)c, "new") : NULL; }
static id arc_opt_self(id o) { return o; }
static objc_class *arc_opt_class(id o) { return o ? object_getClass(o) : NULL; }
static void *arc_poolPush(void) { return (void *)1; }
static void arc_poolPop(void *p) {}
static objc_class *rt_getClass(const char *n) { return objc_getClass(n); }
static objc_class *rt_getMetaClass(const char *n) {
    objc_class *c = objc_getClass(n);
    return c ? c->isa : NULL;
}
static objc_class *rt_loadClassref(objc_class **ref) { return *ref; }
static uint32_t rt_class_getInstanceSize(objc_class *c) {
    return c ? ((class_ro_t *)(c->data & ~3u))->instanceSize : 0;
}
static int rt_class_isMetaClass(objc_class *c) { return c && (((class_ro_t *)(c->data & ~3u))->flags & RO_META); }
static objc_class *rt_class_getSuperclass(objc_class *c) { return c ? c->superclass : NULL; }
static int rt_class_respondsToSelector(objc_class *c, SEL s) { return c && class_lookup(c, s) != NULL; }
static SEL rt_sel_getUid(const char *n) { return sel_intern(n); }
static void *rt_object_getIndexedIvars(id o) {
    return o ? (uint8_t *)o + rt_class_getInstanceSize(object_getClass(o)) : NULL;
}
static objc_class *rt_object_setClass(id o, objc_class *c) {
    objc_class *old = object_getClass(o);
    if (o)
        *(objc_class **)o = c;
    return old;
}
static int rt_sync(id o) { return 0; }
// @property setters emitted by the compiler: objc_setProperty_<atomic|nonatomic>[_copy](self, _cmd, value, offset)
static void rt_setProp(id self, SEL s, id v, int off) { *(id *)((uint8_t *)self + off) = v; }
static void rt_setPropCopy(id self, SEL s, id v, int off) {
    *(id *)((uint8_t *)self + off) = v ? (id)msg(v, "copy") : NULL;
} // objc_sync_enter / exit: games use @synchronized on one thread

// ---------------------------------------------------------------- GCD
typedef struct dq {
    const char *label;
    int main;
} dq;
uint8_t gcd_main_q[64]; // _dispatch_main_q: queue object (dispatch_get_main_queue() is a macro returning &it)
static dq global_q = {"com.apple.root.default-qos", 0};

typedef struct job {
    void *block;            // block, or NULL if fn is set
    void (*fn)(void *);     // dispatch_*_f: guest function
    void *ctx;
    uint64_t when;          // main queue: not before
    struct dgroup *group;
    struct job *next;
} job;

typedef struct dgroup {
    volatile int pending;
    void *notify_block, *notify_q;
} dgroup;

static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bg_cond = PTHREAD_COND_INITIALIZER;
static job *main_head, *main_tail, *bg_head, *bg_tail;
static pthread_t bg_thread;
static int bg_started;

static int is_main_q(void *q) { return q == gcd_main_q || (q && q != &global_q && ((dq *)q)->main); }

static void run_job(job *j) {
    if (j->block)
        block_invoke(j->block);
    else if (j->fn)
        call_guest((void *)j->fn, (uint32_t)j->ctx, 0, 0, 0);
}
static void enqueue(void *q, job *j);
static void group_leave(dgroup *g) {
    if (g && __sync_sub_and_fetch(&g->pending, 1) == 0 && g->notify_block) {
        job *n = calloc(1, sizeof(job));
        n->block = g->notify_block;
        g->notify_block = NULL;
        enqueue(g->notify_q, n);
    }
}

static void *bg_worker(void *arg) {
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), cpu_bg_mask());
    for (;;) {
        pthread_mutex_lock(&q_lock);
        while (!bg_head) {
            int depth = gles_yield_begin();
            pthread_cond_wait(&bg_cond, &q_lock);
            pthread_mutex_unlock(&q_lock);
            gles_yield_end(depth);
            pthread_mutex_lock(&q_lock);
        }
        job *j = bg_head;
        bg_head = j->next;
        if (!bg_head)
            bg_tail = NULL;
        pthread_mutex_unlock(&q_lock);
        run_job(j);
        group_leave(j->group);
        free(j);
    }
    return NULL;
}

static void enqueue(void *q, job *j) {
    pthread_mutex_lock(&q_lock);
    if (is_main_q(q)) {
        if (main_tail)
            main_tail->next = j;
        else
            main_head = j;
        main_tail = j;
    } else {
        if (!bg_started) {
            pthread_attr_t a;
            pthread_attr_init(&a);
            pthread_attr_setstacksize(&a, 1024 * 1024);
            pthread_create(&bg_thread, &a, bg_worker, NULL);
            bg_started = 1;
        }
        if (bg_tail)
            bg_tail->next = j;
        else
            bg_head = j;
        bg_tail = j;
        pthread_cond_signal(&bg_cond);
    }
    pthread_mutex_unlock(&q_lock);
}

/** Runs the due main-queue jobs (UIKit loop, main thread). Jobs queued meanwhile wait for the next frame. */
void gcd_run_main_queue(void) {
    uint64_t now = sceKernelGetProcessTimeWide();
    pthread_mutex_lock(&q_lock);
    job *list = main_head, *keep_head = NULL, *keep_tail = NULL;
    main_head = main_tail = NULL;
    pthread_mutex_unlock(&q_lock);
    while (list) {
        job *j = list;
        list = j->next;
        j->next = NULL;
        if (j->when > now) { // dispatch_after not due yet: keep, in order
            if (keep_tail)
                keep_tail->next = j;
            else
                keep_head = j;
            keep_tail = j;
            continue;
        }
        run_job(j);
        group_leave(j->group);
        free(j);
    }
    if (keep_head) {
        pthread_mutex_lock(&q_lock);
        keep_tail->next = main_head;
        main_head = keep_head;
        if (!main_tail)
            main_tail = keep_tail;
        pthread_mutex_unlock(&q_lock);
    }
}

static job *new_job(void *block, void *fn, void *ctx) {
    job *j = calloc(1, sizeof(job));
    j->block = block ? gcd_block_copy(block) : NULL;
    j->fn = fn;
    j->ctx = ctx;
    return j;
}
static void d_async(void *q, void *block) { enqueue(q, new_job(block, NULL, NULL)); }
static void d_async_f(void *q, void *ctx, void *fn) { enqueue(q, new_job(NULL, fn, ctx)); }
static void d_sync(void *q, void *block) { block_invoke(block); }
static void d_sync_f(void *q, void *ctx, void *fn) { call_guest(fn, (uint32_t)ctx, 0, 0, 0); }
static void d_barrier_async(void *q, void *block) { d_async(q, block); }

// dispatch_time_t: nanoseconds of process time (DISPATCH_TIME_NOW = 0, FOREVER = ~0)
static uint64_t now_ns(void) { return sceKernelGetProcessTimeWide() * 1000ull; }
static uint64_t d_time(uint32_t when_lo, uint32_t when_hi, uint32_t delta_lo, uint32_t delta_hi) {
    uint64_t when = (uint64_t)when_hi << 32 | when_lo;
    int64_t delta = (int64_t)((uint64_t)delta_hi << 32 | delta_lo);
    if (when == ~0ull)
        return when;
    return (when ? when : now_ns()) + delta;
}
static uint64_t d_walltime(void *ts, uint32_t delta_lo, uint32_t delta_hi) {
    return now_ns() + (int64_t)((uint64_t)delta_hi << 32 | delta_lo);
}
// dispatch_after(when (r0:r1), queue (r2), block (r3)): 64-bit args are not aligned on iOS armv7
static void d_after(uint32_t lo, uint32_t hi, void *q, void *block) {
    uint64_t when = (uint64_t)hi << 32 | lo;
    job *j = new_job(block, NULL, NULL);
    if (is_main_q(q)) {
        j->when = when / 1000;
        enqueue(q, j);
    } else
        enqueue(q, j); // background: run as soon as possible (no timed waits there)
}
static void d_after_f(uint32_t lo, uint32_t hi, void *q, void *ctx) {
    l_warn("dispatch_after_f: function argument on the stack not supported, ignored");
}

// dispatch_once(predicate, block): ~0 when done (as libdispatch)
static pthread_mutex_t once_lock = PTHREAD_MUTEX_INITIALIZER;
static void d_once(long *pred, void *block) {
    if (*pred == ~0l)
        return;
    pthread_mutex_lock(&once_lock);
    if (*pred != ~0l) {
        *pred = 1;
        block_invoke(block);
        *pred = ~0l;
    }
    pthread_mutex_unlock(&once_lock);
}
static void d_once_f(long *pred, void *ctx, void *fn) {
    if (*pred == ~0l)
        return;
    pthread_mutex_lock(&once_lock);
    if (*pred != ~0l) {
        *pred = 1;
        call_guest(fn, (uint32_t)ctx, 0, 0, 0);
        *pred = ~0l;
    }
    pthread_mutex_unlock(&once_lock);
}

static void *d_queue_create(const char *label, void *attr) {
    dq *q = calloc(1, sizeof(dq));
    q->label = label ? strdup(label) : "";
    return q;
}
static void *d_get_global_queue(long prio, unsigned long flags) { return &global_q; }
static void *d_get_main_queue(void) { return gcd_main_q; }
static const char *d_queue_get_label(void *q) {
    return q == gcd_main_q ? "com.apple.main-thread" : q ? ((dq *)q)->label : "";
}
static void *d_retain(void *o) { return o; }
static void d_release(void *o) {}
static void d_set_target_queue(void *o, void *q) {}

// groups
static void *d_group_create(void) { return calloc(1, sizeof(dgroup)); }
static void d_group_enter(dgroup *g) { __sync_add_and_fetch(&g->pending, 1); }
static void d_group_leave(dgroup *g) { group_leave(g); }
static void d_group_async(dgroup *g, void *q, void *block) {
    job *j = new_job(block, NULL, NULL);
    j->group = g;
    __sync_add_and_fetch(&g->pending, 1);
    enqueue(q, j);
}
static void d_group_notify(dgroup *g, void *q, void *block) {
    if (!g->pending) {
        d_async(q, block);
        return;
    }
    g->notify_block = gcd_block_copy(block);
    g->notify_q = q;
}
static long d_group_wait(dgroup *g, uint32_t lo, uint32_t hi) {
    uint64_t end = (uint64_t)hi << 32 | lo;
    while (g->pending) {
        if (sceKernelGetThreadId() == uikit_main_tid())
            gcd_run_main_queue(); // waiting on the main thread for main-queue work
        if (end != ~0ull && now_ns() >= end)
            return 1;
        int depth = gles_yield_begin();
        sceKernelDelayThread(1000);
        gles_yield_end(depth);
    }
    return 0;
}

// semaphores
static void *d_sema_create(long value) {
    SceUID s = sceKernelCreateSema("dispatch_sema", 0, value, 0x7FFFFFFF, NULL);
    return (void *)(intptr_t)s;
}
static long d_sema_wait(void *s, uint32_t lo, uint32_t hi) {
    uint64_t end = (uint64_t)hi << 32 | lo;
    int depth = gles_yield_begin();
    int r;
    if (end == ~0ull)
        r = sceKernelWaitSema((SceUID)(intptr_t)s, 1, NULL);
    else {
        uint64_t n = now_ns();
        SceUInt us = end > n ? (SceUInt)((end - n) / 1000) : 0;
        r = sceKernelWaitSema((SceUID)(intptr_t)s, 1, &us);
    }
    gles_yield_end(depth);
    return r < 0;
}
static long d_sema_signal(void *s) {
    sceKernelSignalSema((SceUID)(intptr_t)s, 1);
    return 0;
}

// timer sources: fire on the main loop (handler block re-queued every interval)
typedef struct {
    void *handler, *cancel_handler, *q;
    uint64_t start_ns, interval_ns;
    int resumed, cancelled;
} dsource;
#define MAX_TIMERS 16
static dsource *timers[MAX_TIMERS];
uint8_t gcd_source_type_timer[16];
static void *d_source_create(void *type, uintptr_t handle, unsigned long mask, void *q) {
    dsource *s = calloc(1, sizeof(dsource));
    s->q = q;
    if (type == gcd_source_type_timer) {
        for (int i = 0; i < MAX_TIMERS; i++)
            if (!timers[i]) {
                timers[i] = s;
                break;
            }
    } else
        l_warn("dispatch_source_create: only timer sources are supported");
    return s;
}
static void d_source_set_event_handler(dsource *s, void *block) { s->handler = gcd_block_copy(block); }
static void d_source_set_cancel_handler(dsource *s, void *block) { s->cancel_handler = gcd_block_copy(block); }
// dispatch_source_set_timer(source r0, start r2:r3, interval [sp], leeway [sp+8])
static void d_source_set_timer(dsource *s, uint32_t start_lo, uint32_t start_hi, uint32_t ival_lo, uint32_t ival_hi) {
    uint64_t start = (uint64_t)start_hi << 32 | start_lo;
    s->start_ns = start ? start : now_ns();
    s->interval_ns = (uint64_t)ival_hi << 32 | ival_lo;
}
static void d_resume(void *o) {
    for (int i = 0; i < MAX_TIMERS; i++)
        if (timers[i] == o)
            timers[i]->resumed = 1;
}
static void d_suspend(void *o) {
    for (int i = 0; i < MAX_TIMERS; i++)
        if (timers[i] == o)
            timers[i]->resumed = 0;
}
static void d_source_cancel(dsource *s) {
    s->cancelled = 1;
    for (int i = 0; i < MAX_TIMERS; i++)
        if (timers[i] == s)
            timers[i] = NULL;
    if (s->cancel_handler)
        d_async(s->q, s->cancel_handler);
}
static long d_source_testcancel(dsource *s) { return s->cancelled; }
void gcd_run_timers(void) {
    uint64_t n = now_ns();
    for (int i = 0; i < MAX_TIMERS; i++) {
        dsource *s = timers[i];
        if (!s || !s->resumed || !s->handler || n < s->start_ns)
            continue;
        s->start_ns = s->interval_ns && s->interval_ns != ~0ull ? n + s->interval_ns : ~0ull;
        d_async(s->q, s->handler);
    }
}

#define F(name, fn) {"_" #name, (uintptr_t)(fn), 0}
#define V(name, var) {"_" #name, (uintptr_t)&(var), 1}
#define A(name, arr) {"_" #name, (uintptr_t)(arr), 1}
const import_entry gcd_imports[] = {
    // blocks
    F(_Block_copy, gcd_block_copy), F(_Block_release, block_release), F(_Block_object_assign, block_object_assign),
    F(_Block_object_dispose, block_object_dispose), A(_NSConcreteGlobalBlock, gcd_NSConcreteGlobalBlock),
    A(_NSConcreteMallocBlock, gcd_NSConcreteMallocBlock), A(_NSConcreteStackBlock, gcd_NSConcreteStackBlock),
    // ARC
    F(objc_retain, arc_retain), F(objc_release, arc_release), F(objc_autorelease, arc_retain),
    F(objc_retainAutorelease, arc_retain), F(objc_retainAutoreleasedReturnValue, arc_retain),
    F(objc_autoreleaseReturnValue, arc_retain), F(objc_retainAutoreleaseReturnValue, arc_retain),
    F(objc_unsafeClaimAutoreleasedReturnValue, arc_retain), F(objc_claimAutoreleasedReturnValue, arc_retain),
    F(objc_storeStrong, arc_storeStrong), F(objc_storeWeak, arc_storeWeak), F(objc_initWeak, arc_initWeak),
    F(objc_loadWeak, arc_loadWeak), F(objc_loadWeakRetained, arc_loadWeak), F(objc_destroyWeak, arc_destroyWeak),
    F(objc_copyWeak, arc_copyWeak), F(objc_moveWeak, arc_moveWeak), F(objc_retainBlock, arc_retainBlock),
    F(objc_alloc, arc_alloc), F(objc_allocWithZone, arc_allocWithZone), F(objc_alloc_init, arc_alloc_init),
    F(objc_opt_new, arc_opt_new), F(objc_opt_self, arc_opt_self), F(objc_opt_class, arc_opt_class),
    F(objc_autoreleasePoolPush, arc_poolPush), F(objc_autoreleasePoolPop, arc_poolPop),
    F(objc_sync_enter, rt_sync), F(objc_sync_exit, rt_sync), F(objc_setProperty_atomic, rt_setProp),
    F(objc_setProperty_nonatomic, rt_setProp), F(objc_setProperty_atomic_copy, rt_setPropCopy),
    F(objc_setProperty_nonatomic_copy, rt_setPropCopy),
    // runtime queries
    F(objc_getClass, rt_getClass), F(objc_lookUpClass, rt_getClass), F(objc_getRequiredClass, rt_getClass),
    F(objc_getMetaClass, rt_getMetaClass), F(objc_loadClassref, rt_loadClassref),
    F(class_getInstanceSize, rt_class_getInstanceSize), F(class_isMetaClass, rt_class_isMetaClass),
    F(class_getSuperclass, rt_class_getSuperclass), F(class_respondsToSelector, rt_class_respondsToSelector),
    F(class_getName, class_getName), F(object_getClass, object_getClass), F(object_setClass, rt_object_setClass),
    F(object_getIndexedIvars, rt_object_getIndexedIvars), F(sel_getUid, rt_sel_getUid),
    F(sel_registerName, rt_sel_getUid),
    // GCD
    A(_dispatch_main_q, gcd_main_q), A(_dispatch_source_type_timer, gcd_source_type_timer),
    F(dispatch_async, d_async), F(dispatch_async_f, d_async_f), F(dispatch_sync, d_sync), F(dispatch_sync_f, d_sync_f),
    F(dispatch_barrier_async, d_barrier_async), F(dispatch_barrier_sync, d_sync), F(dispatch_after, d_after),
    F(dispatch_after_f, d_after_f), F(dispatch_once, d_once), F(dispatch_once_f, d_once_f),
    F(dispatch_time, d_time), F(dispatch_walltime, d_walltime), F(dispatch_queue_create, d_queue_create),
    F(dispatch_get_global_queue, d_get_global_queue), F(dispatch_get_main_queue, d_get_main_queue),
    F(dispatch_queue_get_label, d_queue_get_label), F(dispatch_retain, d_retain), F(dispatch_release, d_release),
    F(dispatch_set_target_queue, d_set_target_queue), F(dispatch_group_create, d_group_create),
    F(dispatch_group_enter, d_group_enter), F(dispatch_group_leave, d_group_leave),
    F(dispatch_group_async, d_group_async), F(dispatch_group_notify, d_group_notify),
    F(dispatch_group_wait, d_group_wait), F(dispatch_semaphore_create, d_sema_create),
    F(dispatch_semaphore_wait, d_sema_wait), F(dispatch_semaphore_signal, d_sema_signal),
    F(dispatch_source_create, d_source_create), F(dispatch_source_set_event_handler, d_source_set_event_handler),
    F(dispatch_source_set_cancel_handler, d_source_set_cancel_handler),
    F(dispatch_source_set_timer, d_source_set_timer), F(dispatch_resume, d_resume), F(dispatch_suspend, d_suspend),
    F(dispatch_source_cancel, d_source_cancel), F(dispatch_source_testcancel, d_source_testcancel),
};
const int gcd_imports_count = sizeof(gcd_imports) / sizeof(gcd_imports[0]);
