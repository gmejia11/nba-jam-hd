/**
 * @file objc_rt.c
 * @brief Minimal Objective-C 2.0 runtime: classes, selectors, method lookup, properties.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "macho.h"
#include "objc_rt.h"

// ---------------------------------------------------------------- selectors

#define SEL_TABLE 8192
static const char *sel_table[SEL_TABLE];

static uint32_t str_hash(const char *s) {
    uint32_t h = 2166136261u;
    while (*s)
        h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}

SEL sel_intern(const char *name) {
    uint32_t h = str_hash(name) % SEL_TABLE;
    for (int i = 0; i < SEL_TABLE; i++) {
        const char **slot = &sel_table[(h + i) % SEL_TABLE];
        if (!*slot) {
            *slot = name;
            return name;
        }
        if (*slot == name || !strcmp(*slot, name))
            return *slot;
    }
    fatal_error("selector table full");
}

// ---------------------------------------------------------------- class registry

#define MAX_CLASSES 2048
static struct {
    const char *name;
    objc_class *cls;
} registry[MAX_CLASSES];
static int nregistry;

static class_ro_t *ro_of(objc_class *c) { return (class_ro_t *)(c->data & ~3u); }
const char *class_getName(objc_class *c) { return c ? ro_of(c)->name : "nil"; }

objc_class *objc_getClass(const char *name) {
    for (int i = 0; i < nregistry; i++)
        if (!strcmp(registry[i].name, name))
            return registry[i].cls;
    return NULL;
}

static void register_class(const char *name, objc_class *cls) {
    if (nregistry >= MAX_CLASSES)
        fatal_error("class registry full");
    registry[nregistry].name = name;
    registry[nregistry].cls = cls;
    nregistry++;
}

// ---------------------------------------------------------------- host classes

#define MAX_HOST_TABLES 8
static const host_class_def *host_tables[MAX_HOST_TABLES];
static int nhost_tables;

void objc_register_host_classes(const host_class_def *defs) {
    if (nhost_tables < MAX_HOST_TABLES)
        host_tables[nhost_tables++] = defs;
}

static method_list_t *build_methods(const host_method *m) {
    int n = 0;
    while (m && m[n].sel)
        n++;
    method_list_t *l = calloc(1, sizeof(method_list_t) + n * sizeof(method_t));
    l->entsize_flags = sizeof(method_t);
    l->count = n;
    for (int i = 0; i < n; i++) {
        l->methods[i].name = sel_intern(m[i].sel);
        l->methods[i].types = "";
        l->methods[i].imp = (void *)macho_native_thunk(m[i].fn);
    }
    return l;
}

static objc_class *root_class, *root_meta;

// Category: merge extra host methods into an existing method list.
static void add_methods(objc_class *c, const host_method *m) {
    if (!m || !m[0].sel)
        return;
    class_ro_t *ro = ro_of(c);
    method_list_t *extra = build_methods(m), *old = ro->baseMethods;
    uint32_t n = (old ? old->count : 0) + extra->count;
    method_list_t *l = calloc(1, sizeof(method_list_t) + n * sizeof(method_t));
    l->entsize_flags = sizeof(method_t);
    l->count = n;
    // category methods first: they override the class' own ones
    memcpy(l->methods, extra->methods, extra->count * sizeof(method_t));
    if (old)
        memcpy(l->methods + extra->count, old->methods, old->count * sizeof(method_t));
    ro->baseMethods = l;
}

// Creates class + metaclass pair. Superclass linking is done afterwards.
static objc_class *new_class(const char *name, uint32_t size, const host_method *im, const host_method *cm) {
    objc_class *cls = calloc(1, sizeof(objc_class)), *meta = calloc(1, sizeof(objc_class));
    class_ro_t *ro = calloc(1, sizeof(class_ro_t)), *mro = calloc(1, sizeof(class_ro_t));
    ro->name = mro->name = name;
    ro->instanceStart = 4;
    ro->instanceSize = size ? size : 4;
    ro->baseMethods = build_methods(im);
    mro->flags = RO_META;
    mro->instanceSize = sizeof(objc_class);
    mro->baseMethods = build_methods(cm);
    cls->data = (uintptr_t)ro;
    meta->data = (uintptr_t)mro;
    cls->isa = meta;
    register_class(name, cls);
    return cls;
}

static void link_class(objc_class *cls, objc_class *super) {
    cls->superclass = super;
    if (super) {
        cls->isa->superclass = super->isa;
        if (ro_of(cls)->instanceSize < ro_of(super)->instanceSize)
            ro_of(cls)->instanceSize = ro_of(super)->instanceSize;
    } else {
        cls->isa->superclass = cls; // root metaclass -> root class
    }
}

void objc_rt_init_host(void) {
    // pass 1: create (categories are applied after all classes exist)
    for (int t = 0; t < nhost_tables; t++)
        for (const host_class_def *d = host_tables[t]; d->name; d++)
            if (d->instance_size != HOST_CATEGORY)
                new_class(d->name, d->instance_size, d->imethods, d->cmethods);
    for (int t = 0; t < nhost_tables; t++)
        for (const host_class_def *d = host_tables[t]; d->name; d++)
            if (d->instance_size == HOST_CATEGORY) {
                objc_class *c = objc_getClass(d->name);
                if (!c)
                    fatal_error("category on unknown class %s", d->name);
                add_methods(c, d->imethods);
                add_methods(c->isa, d->cmethods);
            }
    root_class = objc_getClass("NSObject");
    if (!root_class)
        fatal_error("host NSObject class missing");
    root_meta = root_class->isa;
    // pass 2: link (definitions are ordered parent-first)
    for (int t = 0; t < nhost_tables; t++)
        for (const host_class_def *d = host_tables[t]; d->name; d++) {
            if (d->instance_size == HOST_CATEGORY)
                continue;
            objc_class *c = objc_getClass(d->name), *s = d->super ? objc_getClass(d->super) : NULL;
            if (d->super && !s)
                fatal_error("host class %s: unknown superclass %s", d->name, d->super);
            link_class(c, s);
        }
    // all metaclasses: isa -> root metaclass
    for (int i = 0; i < nregistry; i++)
        registry[i].cls->isa->isa = root_meta;
    l_info("objc: %d host classes", nregistry);
}

// Unknown framework class referenced by the game (GKScore, SKPayment...): empty NSObject subclass.
static objc_class *stub_class(const char *name) {
    objc_class *c = objc_getClass(name);
    if (c)
        return c;
    l_warn("objc: creating stub class %s", name);
    c = new_class(strdup(name), 64, NULL, NULL);
    link_class(c, root_class);
    c->isa->isa = root_meta;
    return c;
}

const import_entry *objc_import_lookup(const char *name) {
    static import_entry e;
    static const char cls_p[] = "_OBJC_CLASS_$_", meta_p[] = "_OBJC_METACLASS_$_";
    if (!strncmp(name, cls_p, sizeof(cls_p) - 1)) {
        e = (import_entry){name, (uintptr_t)stub_class(name + sizeof(cls_p) - 1), 1};
        return &e;
    }
    if (!strncmp(name, meta_p, sizeof(meta_p) - 1)) {
        e = (import_entry){name, (uintptr_t)stub_class(name + sizeof(meta_p) - 1)->isa, 1};
        return &e;
    }
    if (!strcmp(name, "___CFConstantStringClassReference")) {
        e = (import_entry){name, (uintptr_t)objc_getClass("__NSCFConstantString"), 1};
        return &e;
    }
    return NULL;
}

// ---------------------------------------------------------------- guest classes

static void unique_method_list(method_list_t *l) {
    if (!l)
        return;
    uint32_t es = l->entsize_flags & ~3u;
    for (uint32_t i = 0; i < l->count; i++) {
        method_t *m = (method_t *)((uint8_t *)l->methods + i * es);
        m->name = sel_intern(m->name);
    }
}

// Non-fragile ivars (objc4 "moveIvars"): a guest class was compiled against the iOS size of its superclass
// (ro->instanceStart). When the real superclass - a host class here, or a guest class that was itself slid - is
// bigger, the class's ivars (their offset variables, read by the game's code) and sizes move up by the
// difference. Without this, host fields of e.g. GLKView overlap the subclass's ivars and the next heap block.
typedef struct {
    int32_t *offset;
    const char *name, *type;
    uint32_t alignment, size;
} ivar_t;
typedef struct {
    uint32_t entsize, count;
    ivar_t first[];
} ivar_list_t;
#define MAX_SLID 2048
static objc_class *slid[MAX_SLID];
static int nslid;
static int is_guest_class(objc_class *c) { return (uintptr_t)c >= MACHO_SLIDE && (uintptr_t)c < macho_text_end() + 0x200000; }
static void slide_ivars(objc_class *c) {
    for (int i = 0; i < nslid; i++)
        if (slid[i] == c)
            return;
    if (nslid < MAX_SLID)
        slid[nslid++] = c;
    objc_class *sup = c->superclass;
    if (!sup)
        return;
    if (is_guest_class(sup))
        slide_ivars(sup);
    class_ro_t *ro = ro_of(c);
    uint32_t super_size = ro_of(sup)->instanceSize;
    if (super_size <= ro->instanceStart)
        return;
    uint32_t delta = super_size - ro->instanceStart;
    ivar_list_t *il = ro->ivars;
    uint32_t align = 4;
    for (uint32_t i = 0; il && i < il->count; i++) {
        ivar_t *iv = (ivar_t *)((uint8_t *)il->first + i * il->entsize);
        if (iv->alignment != ~0u && (1u << iv->alignment) > align)
            align = 1u << iv->alignment;
    }
    delta = (delta + align - 1) & ~(align - 1);
    for (uint32_t i = 0; il && i < il->count; i++) {
        ivar_t *iv = (ivar_t *)((uint8_t *)il->first + i * il->entsize);
        if (iv->offset)
            *iv->offset += delta;
    }
    l_info("objc: %s ivars moved +%u (superclass %s is %u bytes, compiled for %u)", ro->name, (unsigned)delta,
           class_getName(sup), (unsigned)super_size, (unsigned)ro->instanceStart);
    ro->instanceStart += delta;
    ro->instanceSize += delta;
}

void objc_rt_init_guest(uintptr_t classlist, uint32_t nclasses, uintptr_t selrefs, uint32_t nselrefs) {
    SEL *refs = (SEL *)selrefs;
    for (uint32_t i = 0; i < nselrefs; i++)
        refs[i] = sel_intern(refs[i]);
    objc_class **list = (objc_class **)classlist;
    for (uint32_t i = 0; i < nclasses; i++) {
        objc_class *c = list[i];
        unique_method_list(ro_of(c)->baseMethods);
        unique_method_list(ro_of(c->isa)->baseMethods);
        register_class(ro_of(c)->name, c);
        l_info("objc: guest class %s : %s (size %u)", ro_of(c)->name, class_getName(c->superclass),
               (unsigned)ro_of(c)->instanceSize);
    }
    for (uint32_t i = 0; i < nclasses; i++)
        slide_ivars(list[i]);
    l_info("objc: %u selectors uniqued", (unsigned)nselrefs);
}

// Guest categories (__objc_catlist): category_t = {name, cls, instanceMethods, classMethods, protocols,
// instanceProperties}. Their methods go in front of the class' own ones (host or guest class).
typedef struct {
    const char *name;
    objc_class *cls;
    method_list_t *imethods, *cmethods;
    void *protocols, *props;
} guest_category_t;

static void prepend_guest_methods(objc_class *c, method_list_t *extra) {
    if (!extra || !extra->count)
        return;
    unique_method_list(extra);
    class_ro_t *ro = ro_of(c);
    method_list_t *old = ro->baseMethods;
    uint32_t es_new = extra->entsize_flags & ~3u, es_old = old ? old->entsize_flags & ~3u : 0;
    uint32_t n = extra->count + (old ? old->count : 0);
    method_list_t *l = calloc(1, sizeof(method_list_t) + n * sizeof(method_t));
    l->entsize_flags = sizeof(method_t);
    l->count = n;
    for (uint32_t i = 0; i < extra->count; i++)
        l->methods[i] = *(method_t *)((uint8_t *)extra->methods + i * es_new);
    for (uint32_t i = 0; old && i < old->count; i++)
        l->methods[extra->count + i] = *(method_t *)((uint8_t *)old->methods + i * es_old);
    ro->baseMethods = l;
}

void objc_rt_attach_categories(uintptr_t catlist, uint32_t ncats) {
    guest_category_t **list = (guest_category_t **)catlist;
    for (uint32_t i = 0; i < ncats; i++) {
        guest_category_t *cat = list[i];
        if (!cat->cls) {
            l_warn("objc: category %s on unbound class, skipped", cat->name);
            continue;
        }
        prepend_guest_methods(cat->cls, cat->imethods);
        prepend_guest_methods(cat->cls->isa, cat->cmethods);
        l_info("objc: category %s(%s)", class_getName(cat->cls), cat->name);
    }
}

// ---------------------------------------------------------------- lookup

#define CACHE_SIZE 4096
static struct {
    objc_class *cls;
    SEL sel;
    void *imp;
} cache[CACHE_SIZE];
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

static void *find_in_class(objc_class *c, SEL sel) {
    method_list_t *l = ro_of(c)->baseMethods;
    if (!l)
        return NULL;
    uint32_t es = l->entsize_flags & ~3u;
    for (uint32_t i = 0; i < l->count; i++) {
        method_t *m = (method_t *)((uint8_t *)l->methods + i * es);
        if (m->name == sel)
            return m->imp;
    }
    return NULL;
}

void *objc_replace_method(const char *cls_name, const char *sel_name, int class_method, void *fn) {
    objc_class *c = objc_getClass(cls_name);
    if (c && class_method)
        c = c->isa;
    method_list_t *l = c ? ro_of(c)->baseMethods : NULL;
    SEL sel = sel_intern(sel_name);
    for (uint32_t i = 0; l && i < l->count; i++) {
        method_t *m = (method_t *)((uint8_t *)l->methods + i * (l->entsize_flags & ~3u));
        if (m->name == sel) {
            void *old = m->imp;
            m->imp = (void *)macho_native_thunk(fn);
            pthread_mutex_lock(&cache_lock);
            memset(cache, 0, sizeof(cache));
            pthread_mutex_unlock(&cache_lock);
            l_info("objc: %c[%s %s] replaced", class_method ? '+' : '-', cls_name, sel_name);
            return old;
        }
    }
    l_warn("objc: %c[%s %s] not found, not replaced", class_method ? '+' : '-', cls_name, sel_name);
    return NULL;
}

void *class_lookup(objc_class *cls, SEL sel) {
    if (!cls || !sel)
        return NULL;
    uint32_t h = (((uintptr_t)cls >> 3) ^ ((uintptr_t)sel >> 2)) % CACHE_SIZE;
    pthread_mutex_lock(&cache_lock);
    if (cache[h].cls == cls && cache[h].sel == sel) {
        void *imp = cache[h].imp;
        pthread_mutex_unlock(&cache_lock);
        return imp;
    }
    void *imp = NULL;
    for (objc_class *c = cls; c && !imp; c = c->superclass)
        imp = find_in_class(c, sel);
    if (imp) {
        cache[h].cls = cls;
        cache[h].sel = sel;
        cache[h].imp = imp;
    }
    pthread_mutex_unlock(&cache_lock);
    return imp;
}

static void log_missing(objc_class *cls, SEL sel) {
    static struct {
        objc_class *c;
        SEL s;
    } seen[1024];
    static int n;
    for (int i = 0; i < n; i++)
        if (seen[i].c == cls && seen[i].s == sel)
            return;
    if (n < 1024)
        seen[n].c = cls, seen[n].s = sel, n++;
    int meta = ro_of(cls)->flags & RO_META;
    l_warn("objc: missing %c[%s %s] -> nil", meta ? '+' : '-', class_getName(cls), sel);
}

// Ring of recent message sends, dumped by the stall watchdog (uikit.c)
#define TRACE_N 16
static struct {
    objc_class *cls;
    SEL sel;
} trace[TRACE_N];
static volatile uint32_t trace_pos;

void objc_trace_dump(void) {
    uint32_t p = trace_pos;
    for (uint32_t i = 0; i < TRACE_N; i++) {
        uint32_t k = (p + i) % TRACE_N;
        if (trace[k].sel)
            l_warn("  recent msg: [%s %s]", trace[k].cls ? class_getName(trace[k].cls) : "?", trace[k].sel);
    }
}

volatile uint32_t prof_objc_msgs; // frame profile (gles.c PERF)
int objc_log_all; // debugging: log every message sent (set from a patch while chasing a crash)
void (*debug_probe)(const char *what, uint32_t caller); // debugging: called on every message / traced import
void *objc_lookup(id self, SEL sel, uint32_t caller) {
    objc_class *cls = object_getClass(self);
    prof_objc_msgs++;
    if (debug_probe)
        debug_probe(sel, caller);
    if (objc_log_all)
        l_info("msg [%s %s] self %p from 0x%X", cls ? class_getName(cls) : "?", sel ? sel : "?", self,
               (unsigned)(caller - MACHO_SLIDE));
    uint32_t tp = trace_pos++ % TRACE_N;
    trace[tp].cls = cls;
    trace[tp].sel = sel;
    if (!cls) {
        l_error("objc_msgSend: object %p has NULL isa (sel %s)", self, sel ? sel : "?");
        return (void *)objc_nil_imp;
    }
    void *imp = class_lookup(cls, sel);
    if (imp)
        return imp;
    log_missing(cls, sel);
    return (void *)objc_nil_imp;
}

// objc_msgSendSuper2(struct objc_super *{receiver, current_class}, SEL)
void *objc_lookup_super2(id *sup, SEL sel) {
    objc_class *cur = (objc_class *)sup[1];
    void *imp = class_lookup(cur ? cur->superclass : NULL, sel);
    if (imp)
        return imp;
    if (cur && cur->superclass)
        log_missing(cur->superclass, sel);
    return (void *)objc_nil_imp;
}

// ---------------------------------------------------------------- object helpers

objc_class *object_getClass(id obj) { return obj ? *(objc_class **)obj : NULL; }

int object_isClass(id obj) {
    objc_class *isa = object_getClass(obj);
    return isa && (ro_of(isa)->flags & RO_META);
}

int object_isKindOf(id obj, objc_class *cls) {
    for (objc_class *c = object_getClass(obj); c; c = c->superclass)
        if (c == cls)
            return 1;
    return 0;
}

int object_respondsTo(id obj, SEL sel) { return obj && class_lookup(object_getClass(obj), sel_intern(sel)) != NULL; }

// Objective-C++ classes with C++ ivars (std::map, std::string...) have RO_HAS_CXX_STRUCTORS and a .cxx_construct
// method that objc4 runs on every new instance, superclasses first. Without it the ivars stay zeroed: an empty
// std::map then has a NULL begin node (crash on the console, Vita3K reads address 0 without faulting).
#define RO_HAS_CXX_STRUCTORS (1 << 2)
static void cxx_construct(id o, objc_class *cls) {
    objc_class *chain[32];
    int n = 0;
    for (objc_class *c = cls; c && n < 32; c = c->superclass)
        chain[n++] = c;
    static SEL sel;
    if (!sel)
        sel = sel_intern(".cxx_construct");
    while (n--) {
        objc_class *c = chain[n];
        if (!(ro_of(c)->flags & RO_HAS_CXX_STRUCTORS))
            continue;
        void *imp = find_in_class(c, sel); // this class's own constructor only
        if (imp)
            call_guest(imp, (uint32_t)o, (uint32_t)sel, 0, 0);
    }
}

// Debugging leaks: instances created per class (objc_alloc_report)
static struct {
    objc_class *c;
    uint32_t n, bytes;
} alloc_stats[256];
void objc_alloc_report(void) {
    for (int t = 0; t < 10; t++) {
        int best = -1;
        for (int i = 0; i < 256; i++)
            if (alloc_stats[i].c && alloc_stats[i].bytes && (best < 0 || alloc_stats[i].bytes > alloc_stats[best].bytes))
                best = i;
        if (best < 0)
            break;
        l_info("  objc: %u KB in %u %s", alloc_stats[best].bytes / 1024, alloc_stats[best].n,
               class_getName(alloc_stats[best].c));
        alloc_stats[best].bytes = 0;
    }
}
id class_createInstance(objc_class *cls) {
    uint32_t size = ro_of(cls)->instanceSize;
    {
        uint32_t h = ((uintptr_t)cls >> 3) & 255;
        for (int k = 0; k < 256; k++, h = (h + 1) & 255)
            if (alloc_stats[h].c == cls || !alloc_stats[h].c) {
                alloc_stats[h].c = cls, alloc_stats[h].n++, alloc_stats[h].bytes += size + 16;
                break;
            }
    }
    if (size < 16)
        size = 16;
    id o = calloc(1, size + 16); // slack: host stub classes and off-by-small guest accesses
    *(objc_class **)o = cls;
    cxx_construct(o, cls);
    return o;
}

uint32_t msg4(id self, const char *sel, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    if (!self)
        return 0;
    SEL s = sel_intern(sel);
    void *imp = objc_lookup(self, s, 0);
    return call_guest6(imp, (uint32_t)self, (uint32_t)s, a, b, c, d);
}
uint32_t msg(id self, const char *sel) { return msg4(self, sel, 0, 0, 0, 0); }
uint32_t msg1(id self, const char *sel, uint32_t a) { return msg4(self, sel, a, 0, 0, 0); }
uint32_t msg2(id self, const char *sel, uint32_t a, uint32_t b) { return msg4(self, sel, a, b, 0, 0); }

// ---------------------------------------------------------------- runtime C API imports

static id rt_getProperty(id self, SEL cmd, int offset, int atomic) { return *(id *)((uint8_t *)self + offset); }
static void rt_setProperty(id self, SEL cmd, int offset, id value, int atomic, int copy) {
    *(id *)((uint8_t *)self + offset) = value;
}
static void rt_copyStruct(void *dst, const void *src, int size, int atomic, int strong) { memcpy(dst, src, size); }
static void rt_enumerationMutation(id obj) { l_warn("objc: collection %p mutated during enumeration", obj); }
static id rt_NSClassFromString(id name) {
    const char *n = ns_cstr(name);
    objc_class *c = objc_getClass(n);
    // Game Center / StoreKit availability checks use NSClassFromString: report "not available".
    if (c && (!strncmp(n, "GK", 2) || !strncmp(n, "SK", 2)))
        c = NULL;
    l_debug("NSClassFromString(%s) -> %p", n, c);
    return c;
}

static uint8_t empty_cache[64], empty_vtable[64];

const import_entry objc_imports[] = {
    {"_objc_msgSend", (uintptr_t)objc_msgSend, 1},  // raw asm entry (handles alignment itself)
    {"_objc_msgSend_stret", (uintptr_t)objc_msgSend_stret, 1},
    {"_objc_msgSendSuper2", (uintptr_t)objc_msgSendSuper2, 1},
    {"_objc_msgSendSuper2_stret", (uintptr_t)objc_msgSendSuper2_stret, 1},
    {"_objc_getProperty", (uintptr_t)rt_getProperty, 0},
    {"_objc_setProperty", (uintptr_t)rt_setProperty, 0},
    {"_objc_copyStruct", (uintptr_t)rt_copyStruct, 0},
    {"_objc_enumerationMutation", (uintptr_t)rt_enumerationMutation, 0},
    {"_NSClassFromString", (uintptr_t)rt_NSClassFromString, 0},
    {"__objc_empty_cache", (uintptr_t)empty_cache, 1},
    {"__objc_empty_vtable", (uintptr_t)empty_vtable, 1},
};
const int objc_imports_count = sizeof(objc_imports) / sizeof(objc_imports[0]);
