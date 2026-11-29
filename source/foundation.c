/**
 * @file foundation.c
 * @brief Foundation / CoreFoundation emulation as host Objective-C classes.
 * @details All host methods receive (self, _cmd, args...) in the iOS softfp convention. Methods with
 *          float/double arguments or returns are marked SOFTFP. Memory management is a no-op
 *          (retain/release/autorelease return self; nothing is freed): the game allocates few objects.
 */
#include <math.h>
#include <psp2/apputil.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/system_param.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "darwin_printf.h"
#include "hle.h"
#include "log.h"
#include "macho.h"
#include "objc_rt.h"

#define CLS(name) objc_getClass(name)

// ---------------------------------------------------------------- NSObject

static id o_alloc(objc_class *cls, SEL s) { return class_createInstance(cls); }
static id o_allocWithZone(objc_class *cls, SEL s, void *z) { return class_createInstance(cls); }
static id o_new(objc_class *cls, SEL s) { return (id)msg(class_createInstance(cls), "init"); }
static id o_self(id self, SEL s) { return self; }
static void o_void(id self, SEL s) {}
static uint32_t o_zero(id self, SEL s) { return 0; }
static uint32_t o_one(id self, SEL s) { return 1; }
static id o_class(id self, SEL s) { return object_isClass(self) ? self : (id)object_getClass(self); }
static id o_superclass(id self, SEL s) { return object_getClass(self)->superclass; }
static int o_isKindOfClass(id self, SEL s, objc_class *c) { return object_isKindOf(self, c); }
static int o_isMemberOfClass(id self, SEL s, objc_class *c) { return object_getClass(self) == c; }
static int o_respondsToSelector(id self, SEL s, SEL sel) {
    return sel && class_lookup(object_getClass(self), sel) != NULL;
}
static int o_isEqual(id self, SEL s, id other) { return self == other; }
static uint32_t o_hash(id self, SEL s) { return (uint32_t)self >> 2; }
static uint32_t o_retainCount(id self, SEL s) { return 1; }
static id o_description(id self, SEL s) {
    char buf[96];
    snprintf(buf, sizeof(buf), "<%s: %p>", class_getName(object_getClass(self)), self);
    return ns_str(buf);
}
static uint32_t o_performSelector(id self, SEL s, SEL sel) { return msg4(self, sel, 0, 0, 0, 0); }
static uint32_t o_performSelector1(id self, SEL s, SEL sel, id a) { return msg4(self, sel, (uint32_t)a, 0, 0, 0); }
static uint32_t o_performSelector2(id self, SEL s, SEL sel, id a, id b) {
    return msg4(self, sel, (uint32_t)a, (uint32_t)b, 0, 0);
}

// Deferred messages (performSelectorOnMainThread:, performSelector:withObject:afterDelay:, dispatch_async)
typedef struct {
    id target;
    SEL sel;
    id arg;
    void *block;
    uint64_t when;
} deferred;
#define MAX_DEFERRED 128
static deferred defq[MAX_DEFERRED];
static int ndefq;
static pthread_mutex_t defq_lock = PTHREAD_MUTEX_INITIALIZER;

static void defer(id target, SEL sel, id arg, void *block, double delay) {
    pthread_mutex_lock(&defq_lock);
    if (ndefq < MAX_DEFERRED)
        defq[ndefq++] = (deferred){target, sel, arg, block, sceKernelGetProcessTimeWide() + (uint64_t)(delay * 1e6)};
    else
        l_error("deferred queue full");
    pthread_mutex_unlock(&defq_lock);
}

void foundation_run_main_queue(void) {
    uint64_t now = sceKernelGetProcessTimeWide();
    for (int i = 0; i < ndefq;) {
        if (defq[i].when > now) {
            i++;
            continue;
        }
        pthread_mutex_lock(&defq_lock);
        deferred d = defq[i];
        defq[i] = defq[--ndefq];
        pthread_mutex_unlock(&defq_lock);
        if (d.block) {
            void *invoke = ((void **)d.block)[3]; // Block_layout {isa, flags, reserved, invoke, descriptor}
            call_guest(invoke, (uint32_t)d.block, 0, 0, 0);
        } else {
            msg1(d.target, d.sel, (uint32_t)d.arg);
        }
    }
}

static void o_performOnMain(id self, SEL s, SEL sel, id arg, int wait) {
    if (wait)
        msg1(self, sel, (uint32_t)arg); // single-threaded UI: run inline
    else
        defer(self, sel, arg, NULL, 0);
}
// performSelector:withObject:afterDelay: -> (self, _cmd, sel, arg, double delay in r3 + stack)
static void o_performAfterDelay(id self, SEL s, SEL sel, id arg, uint32_t dlo, uint32_t dhi) {
    union { uint32_t w[2]; double d; } v = {{dlo, dhi}};
    defer(self, sel, arg, NULL, v.d);
}

static const host_method nsobject_i[] = {
    {"init", o_self}, {"retain", o_self}, {"autorelease", o_self}, {"release", o_void}, {"dealloc", o_void},
    {"copy", o_self}, {"mutableCopy", o_self}, {"class", o_class}, {"superclass", o_superclass},
    {"isKindOfClass:", o_isKindOfClass}, {"isMemberOfClass:", o_isMemberOfClass},
    {"respondsToSelector:", o_respondsToSelector}, {"isEqual:", o_isEqual}, {"hash", o_hash},
    {"retainCount", o_retainCount}, {"description", o_description}, {"self", o_self},
    {"performSelector:", o_performSelector}, {"performSelector:withObject:", o_performSelector1},
    {"performSelector:withObject:withObject:", o_performSelector2},
    {"performSelectorOnMainThread:withObject:waitUntilDone:", o_performOnMain},
    {"performSelector:withObject:afterDelay:", o_performAfterDelay},
    {"awakeFromNib", o_void},
    {NULL, NULL}};
static const host_method nsobject_c[] = {
    {"alloc", o_alloc}, {"allocWithZone:", o_allocWithZone}, {"new", o_new}, {"initialize", o_void},
    {"load", o_void}, {NULL, NULL}};

// ---------------------------------------------------------------- NSString

id ns_str(const char *s) {
    ns_string *o = (ns_string *)class_createInstance(CLS("NSString"));
    o->str = strdup(s ? s : "");
    o->len = strlen(o->str);
    o->flags = 0x7C8;
    return o;
}

const char *ns_cstr(id s) {
    if (!s)
        return "";
    ns_string *o = s;
    return o->str ? o->str : "";
}

static uint32_t utf8_next(const unsigned char **p) {
    const unsigned char *s = *p;
    uint32_t c = *s++;
    int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    c &= extra ? 0x3F >> extra : 0xFF;
    while (extra-- && (*s & 0xC0) == 0x80)
        c = (c << 6) | (*s++ & 0x3F);
    *p = s;
    return c;
}

static uint32_t utf16_len(const char *s) {
    uint32_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p;)
        n += utf8_next(&p) > 0xFFFF ? 2 : 1;
    return n;
}

static id format_v(const char *fmt, va_list ap) {
    char out[2048];
    va_list cp;
    va_copy(cp, ap);
    words w = {&cp, NULL};
    darwin_vformat(out, sizeof(out), fmt, &w);
    va_end(cp);
    return ns_str(out);
}

static id s_stringWithUTF8String(id cls, SEL s, const char *c) { return c ? ns_str(c) : NULL; }
static id s_stringWithCString(id cls, SEL s, const char *c, int enc) { return c ? ns_str(c) : NULL; }
static id s_stringWithFormat(id cls, SEL s, id fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    id r = format_v(ns_cstr(fmt), ap);
    va_end(ap);
    return r;
}
static id s_string(id cls, SEL s) { return ns_str(""); }
static id s_stringWithString(id cls, SEL s, id o) { return ns_str(ns_cstr(o)); }
static id s_initWithUTF8String(id self, SEL s, const char *c) {
    ns_string *o = self;
    o->str = strdup(c ? c : "");
    o->len = strlen(o->str);
    return self;
}
static id s_initWithFormat(id self, SEL s, id fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    id r = format_v(ns_cstr(fmt), ap);
    va_end(ap);
    return r;
}
static id s_initWithContentsOfFile(id self, SEL s, id path) { return NULL; }
static const char *s_UTF8String(id self, SEL s) { return ns_cstr(self); }
static const char *s_cStringUsingEncoding(id self, SEL s, int enc) { return ns_cstr(self); }
static int s_getCString(id self, SEL s, char *buf, uint32_t max, int enc) {
    snprintf(buf, max, "%s", ns_cstr(self));
    return 1;
}
static uint32_t s_length(id self, SEL s) { return utf16_len(ns_cstr(self)); }
static int s_isEqualToString(id self, SEL s, id o) { return o && !strcmp(ns_cstr(self), ns_cstr(o)); }
static int s_isEqual(id self, SEL s, id o) {
    return o && object_isKindOf(o, CLS("NSString")) && !strcmp(ns_cstr(self), ns_cstr(o));
}
static uint32_t s_hash(id self, SEL s) {
    uint32_t h = 5381;
    for (const char *p = ns_cstr(self); *p; p++)
        h = h * 33 + (uint8_t)*p;
    return h;
}
static int s_compare(id self, SEL s, id o) {
    int r = strcmp(ns_cstr(self), ns_cstr(o));
    return r < 0 ? -1 : r > 0 ? 1 : 0;
}
static int s_compareOptions(id self, SEL s, id o, uint32_t opts) {
    // NSNumericSearch (64): compare version strings like "4.2" vs "3.1.3" numerically
    const char *a = ns_cstr(self), *b = ns_cstr(o);
    if (opts & 64) {
        while (*a || *b) {
            long x = strtol(a, (char **)&a, 10), y = strtol(b, (char **)&b, 10);
            if (x != y)
                return x < y ? -1 : 1;
            if (*a == '.')
                a++;
            if (*b == '.')
                b++;
            if (!*a && !*b)
                break;
        }
        return 0;
    }
    int r = (opts & 1) ? strcasecmp(a, b) : strcmp(a, b);
    return r < 0 ? -1 : r > 0 ? 1 : 0;
}
static id s_stringByAppendingString(id self, SEL s, id o) {
    const char *a = ns_cstr(self), *b = ns_cstr(o);
    char *buf = malloc(strlen(a) + strlen(b) + 1);
    strcpy(buf, a);
    strcat(buf, b);
    id r = ns_str(buf);
    free(buf);
    return r;
}
static id s_stringByAppendingPathComponent(id self, SEL s, id o) {
    char buf[512];
    const char *a = ns_cstr(self);
    snprintf(buf, sizeof(buf), "%s%s%s", a, (*a && a[strlen(a) - 1] != '/') ? "/" : "", ns_cstr(o));
    return ns_str(buf);
}
static id s_stringByReplacing(id self, SEL s, id target, id repl) {
    const char *src = ns_cstr(self), *t = ns_cstr(target), *r = ns_cstr(repl);
    size_t tl = strlen(t), rl = strlen(r);
    if (!tl)
        return self;
    char *out = malloc(strlen(src) * (rl > tl ? rl / tl + 1 : 1) + 1), *d = out;
    while (*src) {
        if (!strncmp(src, t, tl)) {
            memcpy(d, r, rl);
            d += rl;
            src += tl;
        } else
            *d++ = *src++;
    }
    *d = 0;
    id res = ns_str(out);
    free(out);
    return res;
}
SOFTFP static float s_floatValue(id self, SEL s) { return strtof(ns_cstr(self), NULL); }
SOFTFP static double s_doubleValue(id self, SEL s) { return strtod(ns_cstr(self), NULL); }
static int s_intValue(id self, SEL s) { return atoi(ns_cstr(self)); }
static int s_boolValue(id self, SEL s) {
    const char *c = ns_cstr(self);
    return *c == 'Y' || *c == 'y' || *c == 'T' || *c == 't' || (*c >= '1' && *c <= '9');
}
static id s_lastPathComponent(id self, SEL s) {
    const char *c = ns_cstr(self), *p = strrchr(c, '/');
    return ns_str(p ? p + 1 : c);
}
static id s_pathExtension(id self, SEL s) {
    const char *c = ns_cstr(self), *p = strrchr(c, '.');
    return ns_str(p ? p + 1 : "");
}
static int s_hasPrefix(id self, SEL s, id p) { return !strncmp(ns_cstr(self), ns_cstr(p), strlen(ns_cstr(p))); }
static id s_description(id self, SEL s) { return self; }

static const host_method nsstring_i[] = {
    {"initWithUTF8String:", s_initWithUTF8String}, {"initWithFormat:", s_initWithFormat},
    {"initWithContentsOfFile:", s_initWithContentsOfFile},
    {"UTF8String", s_UTF8String}, {"cStringUsingEncoding:", s_cStringUsingEncoding}, {"cString", s_UTF8String},
    {"getCString:maxLength:encoding:", s_getCString}, {"length", s_length},
    {"isEqualToString:", s_isEqualToString}, {"isEqual:", s_isEqual}, {"hash", s_hash},
    {"compare:", s_compare}, {"compare:options:", s_compareOptions},
    {"caseInsensitiveCompare:", s_compare},
    {"stringByAppendingString:", s_stringByAppendingString},
    {"stringByAppendingPathComponent:", s_stringByAppendingPathComponent},
    {"stringByReplacingOccurrencesOfString:withString:", s_stringByReplacing},
    {"floatValue", s_floatValue}, {"doubleValue", s_doubleValue}, {"intValue", s_intValue},
    {"integerValue", s_intValue}, {"boolValue", s_boolValue},
    {"lastPathComponent", s_lastPathComponent}, {"pathExtension", s_pathExtension},
    {"hasPrefix:", s_hasPrefix}, {"description", s_description},
    {NULL, NULL}};
static const host_method nsstring_c[] = {
    {"stringWithUTF8String:", s_stringWithUTF8String}, {"stringWithCString:encoding:", s_stringWithCString},
    {"stringWithCString:", s_stringWithUTF8String}, {"stringWithFormat:", s_stringWithFormat},
    {"string", s_string}, {"stringWithString:", s_stringWithString}, {NULL, NULL}};

// ---------------------------------------------------------------- NSArray / NSMutableArray / NSSet

typedef struct {
    objc_class *isa;
    uint32_t count, cap;
    id *items;
} ns_array_t;

static ns_array_t *arr_new(objc_class *cls) {
    ns_array_t *a = (ns_array_t *)class_createInstance(cls ? cls : CLS("NSMutableArray"));
    return a;
}
static void arr_add(ns_array_t *a, id o) {
    if (a->count == a->cap) {
        a->cap = a->cap ? a->cap * 2 : 8;
        a->items = realloc(a->items, a->cap * sizeof(id));
    }
    a->items[a->count++] = o;
}
id ns_array(void) { return arr_new(NULL); }
void ns_array_add(id arr, id obj) { arr_add(arr, obj); }
uint32_t ns_array_count(id arr) { return arr ? ((ns_array_t *)arr)->count : 0; }
id ns_array_at(id arr, uint32_t i) { return i < ns_array_count(arr) ? ((ns_array_t *)arr)->items[i] : NULL; }
id ns_set_from(id *objs, uint32_t n) {
    ns_array_t *a = arr_new(CLS("NSMutableSet"));
    for (uint32_t i = 0; i < n; i++)
        arr_add(a, objs[i]);
    return a;
}

static id a_array(objc_class *cls, SEL s) { return arr_new(cls); }
static id a_arrayWithCapacity(objc_class *cls, SEL s, uint32_t n) { return arr_new(cls); }
static id a_arrayWithObject(objc_class *cls, SEL s, id o) {
    ns_array_t *a = arr_new(cls);
    arr_add(a, o);
    return a;
}
static id a_arrayWithObjects(objc_class *cls, SEL s, id first, ...) {
    ns_array_t *a = arr_new(cls);
    va_list ap;
    va_start(ap, first);
    for (id o = first; o; o = va_arg(ap, id))
        arr_add(a, o);
    va_end(ap);
    return a;
}
static id a_arrayWithArray(objc_class *cls, SEL s, ns_array_t *src) {
    ns_array_t *a = arr_new(cls);
    for (uint32_t i = 0; src && i < src->count; i++)
        arr_add(a, src->items[i]);
    return a;
}
static id a_initWithCapacity(id self, SEL s, uint32_t n) { return self; }
static uint32_t a_count(ns_array_t *a, SEL s) { return a->count; }
static id a_objectAtIndex(ns_array_t *a, SEL s, uint32_t i) {
    if (i >= a->count) {
        l_error("NSArray objectAtIndex:%u beyond count %u", (unsigned)i, (unsigned)a->count);
        return NULL;
    }
    return a->items[i];
}
static id a_lastObject(ns_array_t *a, SEL s) { return a->count ? a->items[a->count - 1] : NULL; }
static id a_anyObject(ns_array_t *a, SEL s) { return a->count ? a->items[0] : NULL; }
static void a_addObject(ns_array_t *a, SEL s, id o) { arr_add(a, o); }
static void a_removeAllObjects(ns_array_t *a, SEL s) { a->count = 0; }
static void a_removeObject(ns_array_t *a, SEL s, id o) {
    uint32_t j = 0;
    for (uint32_t i = 0; i < a->count; i++)
        if (a->items[i] != o)
            a->items[j++] = a->items[i];
    a->count = j;
}
static void a_removeObjectAtIndex(ns_array_t *a, SEL s, uint32_t idx) {
    if (idx >= a->count)
        return;
    memmove(&a->items[idx], &a->items[idx + 1], (a->count - idx - 1) * sizeof(id));
    a->count--;
}
static void a_insertObject(ns_array_t *a, SEL s, id o, uint32_t idx) {
    arr_add(a, o);
    if (idx < a->count - 1) {
        memmove(&a->items[idx + 1], &a->items[idx], (a->count - 1 - idx) * sizeof(id));
        a->items[idx] = o;
    }
}
static int a_containsObject(ns_array_t *a, SEL s, id o) {
    for (uint32_t i = 0; i < a->count; i++)
        if (a->items[i] == o || msg1(a->items[i], "isEqual:", (uint32_t)o))
            return 1;
    return 0;
}
static uint32_t a_indexOfObject(ns_array_t *a, SEL s, id o) {
    for (uint32_t i = 0; i < a->count; i++)
        if (a->items[i] == o)
            return i;
    return 0x7FFFFFFF; // NSNotFound
}
static id a_allObjects(ns_array_t *a, SEL s) { return a_arrayWithArray(CLS("NSMutableArray"), s, a); }

// NSFastEnumeration: {unsigned long state; id *itemsPtr; unsigned long *mutationsPtr; unsigned long extra[5];}
static uint32_t a_countByEnumerating(ns_array_t *a, SEL s, uint32_t *state, id *buf, uint32_t len) {
    static uint32_t mutations;
    if (state[0] >= a->count)
        return 0;
    uint32_t n = a->count - state[0];
    state[1] = (uint32_t)(a->items + state[0]);
    state[2] = (uint32_t)&mutations;
    state[0] += n;
    return n;
}

typedef struct {
    objc_class *isa;
    ns_array_t *arr;
    uint32_t idx;
} ns_enum_t;
static id a_objectEnumerator(ns_array_t *a, SEL s) {
    ns_enum_t *e = (ns_enum_t *)class_createInstance(CLS("NSEnumerator"));
    e->arr = a;
    return e;
}
static id e_nextObject(ns_enum_t *e, SEL s) { return e->idx < e->arr->count ? e->arr->items[e->idx++] : NULL; }

static id set_withArray(objc_class *cls, SEL s, ns_array_t *src) { return a_arrayWithArray(cls, s, src); }
static id set_withObject(objc_class *cls, SEL s, id o) { return a_arrayWithObject(cls, s, o); }

static const host_method nsarray_i[] = {
    {"count", a_count}, {"objectAtIndex:", a_objectAtIndex}, {"lastObject", a_lastObject},
    {"containsObject:", a_containsObject}, {"indexOfObject:", a_indexOfObject},
    {"countByEnumeratingWithState:objects:count:", a_countByEnumerating},
    {"objectEnumerator", a_objectEnumerator}, {"initWithCapacity:", a_initWithCapacity},
    {"addObject:", a_addObject}, {"removeAllObjects", a_removeAllObjects}, {"removeObject:", a_removeObject},
    {"removeObjectAtIndex:", a_removeObjectAtIndex}, {"insertObject:atIndex:", a_insertObject},
    {"anyObject", a_anyObject}, {"allObjects", a_allObjects}, {"member:", a_anyObject},
    {NULL, NULL}};
static const host_method nsarray_c[] = {
    {"array", a_array}, {"arrayWithCapacity:", a_arrayWithCapacity}, {"arrayWithObject:", a_arrayWithObject},
    {"arrayWithObjects:", a_arrayWithObjects}, {"arrayWithArray:", a_arrayWithArray},
    {"set", a_array}, {"setWithArray:", set_withArray}, {"setWithObject:", set_withObject},
    {"setWithCapacity:", a_arrayWithCapacity}, {NULL, NULL}};
static const host_method nsenum_i[] = {{"nextObject", e_nextObject}, {NULL, NULL}};

// ---------------------------------------------------------------- NSDictionary

typedef struct {
    objc_class *isa;
    uint32_t count, cap;
    id *keys, *vals;
} ns_dict_t;

typedef struct {
    objc_class *isa;
    int is_float;
    double d;
    long long i;
} ns_number_key; // same layout as ns_number_t (defined further down)

// Keys match like Foundation: NSStrings by content, NSNumbers by value (e.g. a font's char -> glyph table),
// anything else through -isEqual:.
static int key_eq(id a, id b) {
    if (a == b)
        return 1;
    if (!a || !b)
        return 0;
    objc_class *ns = CLS("NSString"), *nn = CLS("NSNumber");
    int as = object_isKindOf(a, ns), bs = object_isKindOf(b, ns);
    if (as || bs)
        return as && bs && !strcmp(ns_cstr(a), ns_cstr(b));
    int an = object_isKindOf(a, nn), bn = object_isKindOf(b, nn);
    if (an || bn) {
        if (!(an && bn))
            return 0;
        ns_number_key *x = a, *y = b;
        return x->is_float || y->is_float ? x->d == y->d : x->i == y->i;
    }
    return (msg1(a, "isEqual:", (uint32_t)b) & 0xFF) != 0;
}
static void dict_set(ns_dict_t *d, id key, id val) {
    for (uint32_t i = 0; i < d->count; i++)
        if (key_eq(d->keys[i], key)) {
            d->vals[i] = val;
            return;
        }
    if (d->count == d->cap) {
        d->cap = d->cap ? d->cap * 2 : 8;
        d->keys = realloc(d->keys, d->cap * sizeof(id));
        d->vals = realloc(d->vals, d->cap * sizeof(id));
    }
    d->keys[d->count] = key;
    d->vals[d->count++] = val;
}
static id d_dictionary(objc_class *cls, SEL s) { return class_createInstance(cls); }
static id d_dictionaryWithCapacity(objc_class *cls, SEL s, uint32_t n) { return class_createInstance(cls); }
static id d_dictionaryWithObjectsAndKeys(objc_class *cls, SEL s, id first, ...) {
    ns_dict_t *d = (ns_dict_t *)class_createInstance(cls);
    va_list ap;
    va_start(ap, first);
    for (id v = first; v; v = va_arg(ap, id)) {
        id k = va_arg(ap, id);
        dict_set(d, k, v);
    }
    va_end(ap);
    return d;
}
static id d_dictionaryWithObjectForKey(objc_class *cls, SEL s, id v, id k) {
    ns_dict_t *d = (ns_dict_t *)class_createInstance(cls);
    dict_set(d, k, v);
    return d;
}
static id d_initWithContentsOfFile(id self, SEL s, id path) {
    l_warn("NSDictionary initWithContentsOfFile:%s not supported -> nil", ns_cstr(path));
    return NULL;
}
static id d_objectForKey(ns_dict_t *d, SEL s, id key) {
    for (uint32_t i = 0; i < d->count; i++)
        if (key_eq(d->keys[i], key))
            return d->vals[i];
    return NULL;
}
static void d_setObjectForKey(ns_dict_t *d, SEL s, id val, id key) { dict_set(d, key, val); }
static void d_removeObjectForKey(ns_dict_t *d, SEL s, id key) {
    for (uint32_t i = 0; i < d->count; i++)
        if (key_eq(d->keys[i], key)) {
            d->keys[i] = d->keys[d->count - 1];
            d->vals[i] = d->vals[--d->count];
            return;
        }
}
static uint32_t d_count(ns_dict_t *d, SEL s) { return d->count; }
static id d_allKeys(ns_dict_t *d, SEL s) {
    ns_array_t *a = arr_new(NULL);
    for (uint32_t i = 0; i < d->count; i++)
        arr_add(a, d->keys[i]);
    return a;
}
static id d_allValues(ns_dict_t *d, SEL s) {
    ns_array_t *a = arr_new(NULL);
    for (uint32_t i = 0; i < d->count; i++)
        arr_add(a, d->vals[i]);
    return a;
}
static uint32_t d_countByEnumerating(ns_dict_t *d, SEL s, uint32_t *state, id *buf, uint32_t len) {
    static uint32_t mutations;
    if (state[0] >= d->count)
        return 0;
    uint32_t n = d->count - state[0];
    state[1] = (uint32_t)(d->keys + state[0]);
    state[2] = (uint32_t)&mutations;
    state[0] += n;
    return n;
}

static const host_method nsdict_i[] = {
    {"objectForKey:", d_objectForKey}, {"valueForKey:", d_objectForKey}, {"setObject:forKey:", d_setObjectForKey},
    {"setValue:forKey:", d_setObjectForKey}, {"removeObjectForKey:", d_removeObjectForKey},
    {"count", d_count}, {"allKeys", d_allKeys}, {"allValues", d_allValues},
    {"initWithContentsOfFile:", d_initWithContentsOfFile}, {"initWithCapacity:", a_initWithCapacity},
    {"countByEnumeratingWithState:objects:count:", d_countByEnumerating}, {NULL, NULL}};
static const host_method nsdict_c[] = {
    {"dictionary", d_dictionary}, {"dictionaryWithCapacity:", d_dictionaryWithCapacity},
    {"dictionaryWithObjectsAndKeys:", d_dictionaryWithObjectsAndKeys},
    {"dictionaryWithObject:forKey:", d_dictionaryWithObjectForKey}, {NULL, NULL}};

// ---------------------------------------------------------------- NSNumber

typedef struct {
    objc_class *isa;
    int is_float;
    double d;
    long long i;
} ns_number_t;

static ns_number_t *num_new(void) { return (ns_number_t *)class_createInstance(CLS("NSNumber")); }
static id n_numberWithBool(id c, SEL s, int v) {
    ns_number_t *n = num_new();
    n->i = !!v;
    n->d = n->i;
    return n;
}
static id n_numberWithInt(id c, SEL s, int v) {
    ns_number_t *n = num_new();
    n->i = v;
    n->d = v;
    return n;
}
SOFTFP static id n_numberWithFloat(id c, SEL s, float v) {
    ns_number_t *n = num_new();
    n->is_float = 1;
    n->d = v;
    n->i = (long long)v;
    return n;
}
SOFTFP static id n_numberWithDouble(id c, SEL s, double v) {
    ns_number_t *n = num_new();
    n->is_float = 1;
    n->d = v;
    n->i = (long long)v;
    return n;
}
static int n_intValue(ns_number_t *n, SEL s) { return (int)n->i; }
static int n_boolValue(ns_number_t *n, SEL s) { return n->i != 0 || n->d != 0; }
SOFTFP static float n_floatValue(ns_number_t *n, SEL s) { return (float)n->d; }
SOFTFP static double n_doubleValue(ns_number_t *n, SEL s) { return n->d; }
static int n_isEqual(ns_number_t *n, SEL s, ns_number_t *o) {
    return o && object_isKindOf((id)o, CLS("NSNumber")) && o->d == n->d && o->i == n->i;
}
static id n_stringValue(ns_number_t *n, SEL s) {
    char buf[64];
    if (n->is_float)
        snprintf(buf, sizeof(buf), "%g", n->d);
    else
        snprintf(buf, sizeof(buf), "%lld", n->i);
    return ns_str(buf);
}
static const host_method nsnumber_i[] = {
    {"intValue", n_intValue}, {"integerValue", n_intValue}, {"unsignedIntValue", n_intValue},
    {"boolValue", n_boolValue}, {"floatValue", n_floatValue}, {"doubleValue", n_doubleValue},
    {"isEqual:", n_isEqual}, {"isEqualToNumber:", n_isEqual}, {"stringValue", n_stringValue},
    {"description", n_stringValue}, {NULL, NULL}};
static const host_method nsnumber_c[] = {
    {"numberWithBool:", n_numberWithBool}, {"numberWithInt:", n_numberWithInt},
    {"numberWithInteger:", n_numberWithInt}, {"numberWithUnsignedInt:", n_numberWithInt},
    {"numberWithFloat:", n_numberWithFloat}, {"numberWithDouble:", n_numberWithDouble}, {NULL, NULL}};

// NSNumberFormatter (StoreKit price display): setters ignored, stringFromNumber: plain formatting.
static id nf_stringFromNumber(id self, SEL s, ns_number_t *n) { return n ? n_stringValue(n, s) : ns_str(""); }
static const host_method nsnumberformatter_i[] = {
    {"setFormatterBehavior:", o_void}, {"setNumberStyle:", o_void}, {"setLocale:", o_void},
    {"stringFromNumber:", nf_stringFromNumber}, {NULL, NULL}};

// ---------------------------------------------------------------- NSURL

typedef struct {
    objc_class *isa;
    id path;
} ns_url_t;
static id url_new(id path) {
    ns_url_t *u = (ns_url_t *)class_createInstance(CLS("NSURL"));
    u->path = path;
    return u;
}
static id u_fileURLWithPath(id c, SEL s, id path) { return url_new(path); }
static id u_URLWithString(id c, SEL s, id str) { return url_new(str); }
static id u_path(ns_url_t *u, SEL s) { return u->path; }
static const host_method nsurl_i[] = {
    {"path", u_path}, {"absoluteString", u_path}, {"relativePath", u_path}, {"description", u_path}, {NULL, NULL}};
static const host_method nsurl_c[] = {
    {"fileURLWithPath:", u_fileURLWithPath}, {"URLWithString:", u_URLWithString}, {NULL, NULL}};

// ---------------------------------------------------------------- NSBundle

static id the_bundle;
static id b_mainBundle(id c, SEL s) {
    if (!the_bundle)
        the_bundle = class_createInstance(CLS("NSBundle"));
    return the_bundle;
}
static id b_resourcePath(id self, SEL s) {
    char p[256];
    snprintf(p, sizeof(p), "%s", BUNDLE_PATH);
    p[strlen(p) - 1] = 0; // strip trailing slash, as NSBundle does
    return ns_str(p);
}
// Localization folder for the console language (SCE_SYSTEM_PARAM_LANG_*), English as fallback.
static const char *bundle_lproj(void) {
    static const char *lproj;
    if (!lproj) {
        int lang = 1;
        sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &lang);
        switch (lang) {
        case SCE_SYSTEM_PARAM_LANG_JAPANESE: lproj = "Japanese.lproj"; break;
        case SCE_SYSTEM_PARAM_LANG_FRENCH: lproj = "French.lproj"; break;
        case SCE_SYSTEM_PARAM_LANG_SPANISH: lproj = "Spanish.lproj"; break;
        case SCE_SYSTEM_PARAM_LANG_GERMAN: lproj = "German.lproj"; break;
        case SCE_SYSTEM_PARAM_LANG_ITALIAN: lproj = "Italian.lproj"; break;
        default: lproj = "English.lproj"; break;
        }
        l_info("NSBundle: system language %d -> %s", lang, lproj);
    }
    return lproj;
}

// File existence cache. iOS games probe the same paths over and over (NBA Elite 11: ~22,000 checks while loading a
// match, most of them missing files in Documents before the bundle); a stat on the memory card is slow, so results
// are remembered. Any create / delete / rename made through the loader empties the cache (file_cache_invalidate).
#define FX_SLOTS 8192
static struct {
    uint32_t hash;
    char *path;
    int8_t exists;
} fx_cache[FX_SLOTS];
static int fx_used;
static uint32_t fx_hash(const char *p) {
    uint32_t h = 2166136261u;
    while (*p)
        h = (h ^ (uint8_t)*p++) * 16777619u;
    return h ? h : 1;
}
void file_cache_invalidate(void) {
    if (!fx_used)
        return;
    for (int i = 0; i < FX_SLOTS; i++)
        if (fx_cache[i].path) {
            free(fx_cache[i].path);
            fx_cache[i].path = NULL;
            fx_cache[i].hash = 0;
        }
    fx_used = 0;
}
// Bundle directories (read-only) are listed once: a file not in the listing is missing without a card access,
// even the first time it is probed (the game probes a loose file before each archive lookup: 4-9 ms per new name).
#define DIRL_MAX 16
static struct {
    char *dir;          // with trailing '/'
    uint32_t *hashes;   // sorted name hashes
    int n;
} dirl[DIRL_MAX];
static int dirl_n;
static int u32cmp(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}
// 1 = surely missing (bundle directory listed and the name is not there), -1 = listed (exists), 0 = unknown
static int dir_says_missing(const char *p) {
    if (strncmp(p, BUNDLE_PATH, strlen(BUNDLE_PATH)))
        return 0;
    const char *slash = strrchr(p, '/');
    if (!slash)
        return 0;
    size_t dl = slash - p + 1;
    int k;
    for (k = 0; k < dirl_n; k++)
        if (strlen(dirl[k].dir) == dl && !strncmp(dirl[k].dir, p, dl))
            break;
    if (k == dirl_n) {
        if (dirl_n >= DIRL_MAX)
            return 0;
        char d[512];
        snprintf(d, sizeof(d), "%.*s", (int)dl, p);
        SceUID fd = sceIoDopen(d);
        if (fd < 0) { // directory missing: every file in it is missing
            dirl[dirl_n].dir = strdup(d), dirl[dirl_n].hashes = NULL, dirl[dirl_n].n = 0;
            return dirl_n++, 1;
        }
        int cap = 256, n = 0;
        uint32_t *hs = malloc(cap * sizeof(uint32_t));
        SceIoDirent e;
        while (sceIoDread(fd, &e) > 0) {
            if (n == cap)
                hs = realloc(hs, (cap *= 2) * sizeof(uint32_t));
            hs[n++] = fx_hash(e.d_name);
        }
        sceIoDclose(fd);
        qsort(hs, n, sizeof(uint32_t), u32cmp);
        dirl[dirl_n].dir = strdup(d), dirl[dirl_n].hashes = hs, dirl[dirl_n].n = n;
        l_info("files: %s listed (%d entries)", d, n);
        k = dirl_n++;
    }
    uint32_t h = fx_hash(slash + 1);
    return bsearch(&h, dirl[k].hashes, dirl[k].n, sizeof(uint32_t), u32cmp) ? -1 : 1;
}
static int file_exists(const char *p) {
    int d = dir_says_missing(p);
    if (d)
        return d < 0; // listed: no stat (a stat scans the directory again: slow in big directories)
    uint32_t h = fx_hash(p);
    for (int k = 0; k < 16; k++) {
        int i = (h + k) & (FX_SLOTS - 1);
        if (!fx_cache[i].path)
            break;
        if (fx_cache[i].hash == h && !strcmp(fx_cache[i].path, p))
            return fx_cache[i].exists;
    }
    SceIoStat st;
    int r = sceIoGetstat(p, &st) >= 0;
    if (fx_used > FX_SLOTS * 3 / 4) // full: start over
        file_cache_invalidate();
    for (int k = 0; k < 16; k++) {
        int i = (h + k) & (FX_SLOTS - 1);
        if (!fx_cache[i].path) {
            fx_cache[i].hash = h, fx_cache[i].path = strdup(p), fx_cache[i].exists = r;
            fx_used++;
            break;
        }
    }
    return r;
}

// For darwin.c / darwin_ext.inc: cached existence check (read-only fopen / open of a missing file fails without
// touching the memory card - the game probes loose files before each archive lookup), and marking a file the loader
// just created, instead of emptying the whole cache on every save.
int loader_file_exists(const char *p) { return file_exists(p); }
void file_cache_mark(const char *p, int exists) {
    uint32_t h = fx_hash(p);
    for (int k = 0; k < 16; k++) {
        int i = (h + k) & (FX_SLOTS - 1);
        if (!fx_cache[i].path)
            return; // not cached: nothing to update
        if (fx_cache[i].hash == h && !strcmp(fx_cache[i].path, p)) {
            fx_cache[i].exists = exists;
            return;
        }
    }
}

// Like NSBundle: bundle root first, then <language>.lproj, then English.lproj.
static id b_pathForResource(id self, SEL s, id name, id type) {
    char p[512];
    const char *t = ns_cstr(type), *dot = *t ? "." : "";
    const char *dirs[] = {"", bundle_lproj(), "English.lproj"};
    for (int i = 0; i < 3; i++) {
        snprintf(p, sizeof(p), BUNDLE_PATH "%s%s%s%s%s", dirs[i], *dirs[i] ? "/" : "", ns_cstr(name), dot, t);
        if (file_exists(p))
            return ns_str(p);
    }
    l_warn("NSBundle pathForResource: %s%s%s not found", ns_cstr(name), dot, t);
    return NULL;
}
static id b_localizedString(id self, SEL s, id key, id value, id table) {
    return value && *ns_cstr(value) ? value : key;
}
static id b_objectForInfoDictionaryKey(id self, SEL s, id key) {
    const char *k = ns_cstr(key);
    if (!strcmp(k, "CFBundleVersion") || !strcmp(k, "CFBundleShortVersionString"))
        return ns_str(GAME_VERSION);
    if (!strcmp(k, "CFBundleIdentifier"))
        return ns_str(GAME_BUNDLE_ID);
    if (!strcmp(k, "CFBundleDisplayName") || !strcmp(k, "CFBundleName"))
        return ns_str(GAME_NAME);
    return NULL;
}
static const host_method nsbundle_i[] = {
    {"resourcePath", b_resourcePath}, {"bundlePath", b_resourcePath}, {"pathForResource:ofType:", b_pathForResource},
    {"localizedStringForKey:value:table:", b_localizedString},
    {"objectForInfoDictionaryKey:", b_objectForInfoDictionaryKey}, {NULL, NULL}};
static const host_method nsbundle_c[] = {{"mainBundle", b_mainBundle}, {NULL, NULL}};

// ---------------------------------------------------------------- NSTimer

typedef struct {
    objc_class *isa;
    id target;
    SEL sel;
    id userInfo;
    double interval;
    int repeats, valid;
    uint64_t next;
} ns_timer_t;

#define MAX_TIMERS 128
static ns_timer_t *timers[MAX_TIMERS];

static id timer_register(ns_timer_t *t);
// +scheduledTimerWithTimeInterval:(double) target: selector: userInfo: repeats:
// softfp: self r0, _cmd r1, interval r2:r3, then stack: target, selector, userInfo, repeats
static id t_scheduled(id c, SEL s, uint32_t ilo, uint32_t ihi, id target, SEL sel, id info, int repeats) {
    union { uint32_t w[2]; double d; } v = {{ilo, ihi}};
    ns_timer_t *t = (ns_timer_t *)class_createInstance(CLS("NSTimer"));
    t->target = target;
    t->sel = sel;
    t->userInfo = info;
    t->interval = v.d > 0.0001 ? v.d : 0.0001;
    t->repeats = repeats & 0xFF;
    t->valid = 1;
    t->next = sceKernelGetProcessTimeWide() + (uint64_t)(t->interval * 1e6);
    return timer_register(t);
}
// Adds a timer to the run loop (scheduledTimer..., -[NSRunLoop addTimer:forMode:]).
static id timer_register(ns_timer_t *t) {
    for (int i = 0; i < MAX_TIMERS; i++)
        if (timers[i] == t)
            return t;
    id target = t->target;
    SEL sel = t->sel;
    for (int i = 0; i < MAX_TIMERS; i++)
        if (!timers[i] || !timers[i]->valid) {
            timers[i] = t;
            l_info("NSTimer: %.4fs -> [%s %s] repeats=%d", t->interval, class_getName(object_getClass(target)),
                   sel, t->repeats);
            return t;
        }
    l_error("NSTimer: too many timers");
    return t;
}
static void t_invalidate(ns_timer_t *t, SEL s) { t->valid = 0; }
static int t_isValid(ns_timer_t *t, SEL s) { return t->valid; }
static id t_userInfo(ns_timer_t *t, SEL s) { return t->userInfo; }
static void t_fire(ns_timer_t *t, SEL s) { msg1(t->target, t->sel, (uint32_t)t); }
// +timerWithTimeInterval:target:selector:userInfo:repeats: (not scheduled until -[NSRunLoop addTimer:forMode:])
static id t_timerWith(id c, SEL s, uint32_t ilo, uint32_t ihi, id target, SEL sel, id info, int repeats) {
    union { uint32_t w[2]; double d; } v = {{ilo, ihi}};
    ns_timer_t *t = (ns_timer_t *)class_createInstance(CLS("NSTimer"));
    t->target = target, t->sel = sel, t->userInfo = info;
    t->interval = v.d > 0.0001 ? v.d : 0.0001;
    t->repeats = repeats & 0xFF;
    t->valid = 1;
    t->next = sceKernelGetProcessTimeWide() + (uint64_t)(t->interval * 1e6);
    return t;
}
static void rl_addTimer(id self, SEL s, ns_timer_t *t, id mode) {
    if (t)
        timer_register(t);
}

void foundation_run_displaylinks(void);
uint64_t foundation_next_displaylink(void);
void foundation_run_timers(void) {
    uint64_t now = sceKernelGetProcessTimeWide();
    for (int i = 0; i < MAX_TIMERS; i++) {
        ns_timer_t *t = timers[i];
        if (!t || !t->valid || t->next > now)
            continue;
        uint64_t period = (uint64_t)(t->interval * 1e6);
        t->next += period;
        if (t->next < now) // fell behind: don't try to catch up
            t->next = now + period;
        if (!t->repeats)
            t->valid = 0;
        msg1(t->target, t->sel, (uint32_t)t);
    }
    foundation_run_displaylinks();
}

double foundation_next_timer_delay(void) {
    uint64_t now = sceKernelGetProcessTimeWide(), best = now + 16666;
    uint64_t dl = foundation_next_displaylink();
    if (dl && dl < best)
        best = dl;
    for (int i = 0; i < MAX_TIMERS; i++)
        if (timers[i] && timers[i]->valid && timers[i]->next < best)
            best = timers[i]->next;
    return best > now ? (best - now) / 1e6 : 0;
}

static const host_method nstimer_i[] = {
    {"invalidate", t_invalidate}, {"isValid", t_isValid}, {"userInfo", t_userInfo}, {"fire", t_fire}, {NULL, NULL}};
static const host_method nstimer_c[] = {
    {"scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:", t_scheduled},
    {"timerWithTimeInterval:target:selector:userInfo:repeats:", t_timerWith}, {NULL, NULL}};

// ---------------------------------------------------------------- NSRunLoop / NSThread / pools / assertion

static id dummy_singleton(const char *cls) {
    static struct {
        const char *n;
        id o;
    } s[16];
    for (int i = 0; i < 16; i++) {
        if (s[i].n && !strcmp(s[i].n, cls))
            return s[i].o;
        if (!s[i].n) {
            s[i].n = cls;
            s[i].o = class_createInstance(CLS(cls));
            return s[i].o;
        }
    }
    return NULL;
}
static id rl_current(id c, SEL s) { return dummy_singleton("NSRunLoop"); }
static void *rl_getCFRunLoop(id self, SEL s) { return self; }
static void rl_addTimer(id self, SEL s, ns_timer_t *t, id mode);
// -runMode:beforeDate: / -runUntilDate: on a secondary thread (network / SDK threads keep a run loop alive with
// "while (!done) [[NSRunLoop currentRunLoop] runMode:... beforeDate:...]"): there are no sources to wait for here,
// so wait a little (GL token released) instead of returning at once - that loop spun creating NSDates until the
// heap ran out. On the main thread, run the deferred work instead.
static int rl_runMode(id self, SEL s, id mode, id date) {
    if (sceKernelGetThreadId() == uikit_main_tid()) {
        foundation_run_main_queue();
        return 1;
    }
    extern int gles_yield_begin(void);
    extern void gles_yield_end(int);
    int g = gles_yield_begin();
    sceKernelDelayThread(50000);
    gles_yield_end(g);
    return 1;
}
static void rl_runUntilDate(id self, SEL s, id date) { rl_runMode(self, s, NULL, date); }
static const host_method nsrunloop_i[] = {{"getCFRunLoop", rl_getCFRunLoop}, {"addTimer:forMode:", rl_addTimer},
                                         {"runMode:beforeDate:", rl_runMode}, {"runUntilDate:", rl_runUntilDate},
                                         {"addPort:forMode:", o_void}, {"removePort:forMode:", o_void},
                                         {NULL, NULL}};
static const host_method nsrunloop_c[] = {{"currentRunLoop", rl_current}, {"mainRunLoop", rl_current}, {NULL, NULL}};

static SceUID main_thread_id;
static int th_isMainThread(id c, SEL s) { return sceKernelGetThreadId() == main_thread_id; }
SceUID uikit_main_tid(void) { return main_thread_id; }
static const host_method nsthread_c[] = {{"isMainThread", th_isMainThread}, {NULL, NULL}};
static const host_method nsthread_i[] = {{"isMainThread", th_isMainThread}, {NULL, NULL}};

static const host_method nspool_i[] = {{"drain", o_void}, {NULL, NULL}};

static id ah_current(id c, SEL s) { return dummy_singleton("NSAssertionHandler"); }
static void ah_failMethod(id self, SEL s, SEL sel, id obj, id file, int line, id desc) {
    l_error("NSAssert failed: -[%s %s] %s:%d %s", class_getName(object_getClass(obj)), sel, ns_cstr(file), line,
            ns_cstr(desc));
}
static void ah_failFunction(id self, SEL s, id fn, id file, int line, id desc) {
    l_error("NSCAssert failed: %s %s:%d %s", ns_cstr(fn), ns_cstr(file), line, ns_cstr(desc));
}
static const host_method nsassert_i[] = {
    {"handleFailureInMethod:object:file:lineNumber:description:", ah_failMethod},
    {"handleFailureInFunction:file:lineNumber:description:", ah_failFunction}, {NULL, NULL}};
static const host_method nsassert_c[] = {{"currentHandler", ah_current}, {NULL, NULL}};

// NSError (StoreKit/GameKit callbacks never produce errors here, but keep the API answering)
static id er_desc(id self, SEL s) { return ns_str("error"); }
static const host_method nserror_i[] = {{"localizedDescription", er_desc}, {"code", o_zero}, {NULL, NULL}};

// ---------------------------------------------------------------- NSNotificationCenter

typedef struct {
    id observer;
    SEL sel;
    const char *name;
    id object;
} observer_t;
#define MAX_OBSERVERS 256
static observer_t observers[MAX_OBSERVERS];

typedef struct {
    objc_class *isa;
    id name, object, userInfo;
} ns_notification_t;

static id nc_default(id c, SEL s) { return dummy_singleton("NSNotificationCenter"); }
static void nc_addObserver(id self, SEL s, id obs, SEL sel, id name, id object) {
    for (int i = 0; i < MAX_OBSERVERS; i++)
        if (!observers[i].observer) {
            observers[i] = (observer_t){obs, sel, name ? strdup(ns_cstr(name)) : NULL, object};
            l_info("NSNotificationCenter: %s observes %s -> %s", class_getName(object_getClass(obs)),
                   name ? ns_cstr(name) : "(all)", sel);
            return;
        }
    l_error("NSNotificationCenter: too many observers");
}
static void nc_removeObserverNamed(id self, SEL s, id obs, id name, id object) {
    for (int i = 0; i < MAX_OBSERVERS; i++)
        if (observers[i].observer == obs && (!name || (observers[i].name && !strcmp(observers[i].name, ns_cstr(name)))))
            observers[i].observer = NULL;
}
static void nc_removeObserver(id self, SEL s, id obs) { nc_removeObserverNamed(self, s, obs, NULL, NULL); }

void ns_post_notification(const char *name, id object) {
    ns_notification_t *n = (ns_notification_t *)class_createInstance(CLS("NSNotification"));
    n->name = ns_str(name);
    n->object = object;
    l_info("notification: %s", name);
    for (int i = 0; i < MAX_OBSERVERS; i++) {
        observer_t o = observers[i];
        if (o.observer && (!o.name || !strcmp(o.name, name)) && (!o.object || o.object == object))
            msg1(o.observer, o.sel, (uint32_t)n);
    }
}
static void nc_post(id self, SEL s, id name, id object) { ns_post_notification(ns_cstr(name), object); }
static id ntf_name(ns_notification_t *n, SEL s) { return n->name; }
static id ntf_object(ns_notification_t *n, SEL s) { return n->object; }
static id ntf_userInfo(ns_notification_t *n, SEL s) { return n->userInfo; }

static const host_method nsnc_i[] = {
    {"addObserver:selector:name:object:", nc_addObserver}, {"removeObserver:", nc_removeObserver},
    {"removeObserver:name:object:", nc_removeObserverNamed}, {"postNotificationName:object:", nc_post},
    {NULL, NULL}};
static const host_method nsnc_c[] = {{"defaultCenter", nc_default}, {NULL, NULL}};
static const host_method nsnotif_i[] = {
    {"name", ntf_name}, {"object", ntf_object}, {"userInfo", ntf_userInfo}, {NULL, NULL}};

#include "foundation_ext.inc"

// ---------------------------------------------------------------- class table

const host_class_def foundation_classes[] = {
    {"NSObject", NULL, 4, nsobject_i, nsobject_c},
    {"NSString", "NSObject", sizeof(ns_string), nsstring_i, nsstring_c},
    {"NSMutableString", "NSString", sizeof(ns_string), NULL, NULL},
    {"__NSCFConstantString", "NSString", sizeof(ns_string), NULL, NULL},
    {"NSArray", "NSObject", sizeof(ns_array_t), nsarray_i, nsarray_c},
    {"NSMutableArray", "NSArray", sizeof(ns_array_t), NULL, NULL},
    {"NSSet", "NSArray", sizeof(ns_array_t), NULL, NULL},
    {"NSMutableSet", "NSSet", sizeof(ns_array_t), NULL, NULL},
    {"NSEnumerator", "NSObject", sizeof(ns_enum_t), nsenum_i, NULL},
    {"NSDictionary", "NSObject", sizeof(ns_dict_t), nsdict_i, nsdict_c},
    {"NSMutableDictionary", "NSDictionary", sizeof(ns_dict_t), NULL, NULL},
    {"NSNumber", "NSObject", sizeof(ns_number_t), nsnumber_i, nsnumber_c},
    {"NSNumberFormatter", "NSObject", 16, nsnumberformatter_i, NULL},
    {"NSURL", "NSObject", sizeof(ns_url_t), nsurl_i, nsurl_c},
    {"NSBundle", "NSObject", 16, nsbundle_i, nsbundle_c},
    {"NSTimer", "NSObject", sizeof(ns_timer_t), nstimer_i, nstimer_c},
    {"NSRunLoop", "NSObject", 16, nsrunloop_i, nsrunloop_c},
    {"NSThread", "NSObject", 16, nsthread_i, nsthread_c},
    {"NSAutoreleasePool", "NSObject", 16, nspool_i, NULL},
    {"NSAssertionHandler", "NSObject", 16, nsassert_i, nsassert_c},
    {"NSError", "NSObject", 16, nserror_i, NULL},
    {"NSNotificationCenter", "NSObject", 16, nsnc_i, nsnc_c},
    {"NSNotification", "NSObject", sizeof(ns_notification_t), nsnotif_i, NULL},
    // foundation_ext.inc
    {"NSData", "NSObject", sizeof(ns_data_t), nsdata_i, nsdata_c},
    {"NSMutableData", "NSData", sizeof(ns_data_t), NULL, NULL},
    {"NSDate", "NSObject", sizeof(ns_date_t), nsdate_i, nsdate_c},
    {"NSFileManager", "NSObject", 16, nsfilemanager_i, nsfilemanager_c},
    {"NSUserDefaults", "NSObject", 16, nsuserdefaults_i, nsuserdefaults_c},
    {"NSLock", "NSObject", sizeof(ns_lock_t), nslock_i, NULL},
    {"NSRecursiveLock", "NSLock", sizeof(ns_lock_t), NULL, NULL},
    {"NSCondition", "NSLock", sizeof(ns_lock_t), NULL, NULL},
    {"NSConditionLock", "NSLock", sizeof(ns_lock_t), NULL, NULL},
    {"NSNull", "NSObject", 16, NULL, nsnull_c},
    {"NSProcessInfo", "NSObject", 16, nsprocessinfo_i, nsprocessinfo_c},
    {"NSLocale", "NSObject", 16, nslocale_i, nslocale_c},
    {"NSTimeZone", "NSObject", 16, nstimezone_i, nstimezone_c},
    {"NSValue", "NSObject", sizeof(ns_value_t), nsvalue_i, nsvalue_c},
    {"NSCharacterSet", "NSObject", sizeof(ns_charset_t), nscharset_i, nscharset_c},
    {"NSMutableCharacterSet", "NSCharacterSet", sizeof(ns_charset_t), NULL, NULL},
    {"NSException", "NSObject", sizeof(ns_exception_t), nsexception_i, nsexception_c},
    {"CADisplayLink", "NSObject", sizeof(ca_link_t), cadisplaylink_i, cadisplaylink_c},
    {"NSString", NULL, HOST_CATEGORY, nsstring_ext_i, nsstring_ext_c},
    {"NSArray", NULL, HOST_CATEGORY, nsarray_ext_i, nsarray_ext_c},
    {"NSSet", NULL, HOST_CATEGORY, nsset_ext_i, NULL},
    {"NSDictionary", NULL, HOST_CATEGORY, nsdict_ext_i, nsdict_ext_c},
    {"NSNumber", NULL, HOST_CATEGORY, nsnumber_ext_i, nsnumber_ext_c},
    {"NSBundle", NULL, HOST_CATEGORY, nsbundle_ext_i, NULL},
    {"NSURL", NULL, HOST_CATEGORY, nsurl_ext_i, NULL},
    {"NSError", NULL, HOST_CATEGORY, nserror_ext_i, nserror_ext_c},
    {"NSThread", NULL, HOST_CATEGORY, nsthread_ext_i, nsthread_ext_c},
    {"NSObject", NULL, HOST_CATEGORY, nsobject_bg_i, nsobject_bg_i},
    {"NSObject", NULL, HOST_CATEGORY, nsobject_ios9_i, nsobject_ios9_c},
    {"NSString", NULL, HOST_CATEGORY, nsstring_ios9_i, nsstring_ios9_c},
    {"NSBundle", NULL, HOST_CATEGORY, NULL, nsbundle_ios9_c},
    {"NSProcessInfo", NULL, HOST_CATEGORY, nsprocessinfo_ios9_i, NULL},
    {NULL}};

// ---------------------------------------------------------------- C functions (CoreFoundation & co.)

volatile uint32_t cf_time_calls;
// The game's frame limiter busy-waits on CFAbsoluteTimeGetCurrent; back-to-back calls (< 30 us apart)
// mark that loop, so its duration = idle time left in the frame (read by gles_present).
volatile uint64_t cf_spin_us;
static uint64_t cf_prev, cf_spin_start;
static int cf_in_spin;
SOFTFP static double cf_AbsoluteTimeGetCurrent(void) {
    cf_time_calls++;
    uint64_t now = sceKernelGetProcessTimeWide();
    if (now - cf_prev < 30) {
        if (!cf_in_spin)
            cf_spin_start = cf_prev, cf_in_spin = 1;
        cf_spin_us = now - cf_spin_start;
    } else
        cf_in_spin = 0;
    cf_prev = now;
    // seconds since 2001-01-01 (only differences matter to the game)
    return sceKernelGetProcessTimeWide() / 1e6 + 6e8;
}
static id cf_ArrayCreateMutable(void *alloc, int cap, void *cb) { return ns_array(); }
static void cf_ArrayAppendValue(id a, id v) { ns_array_add(a, v); }
static int cf_ArrayGetCount(id a) { return ns_array_count(a); }
static id cf_ArrayGetValueAtIndex(id a, int i) { return ns_array_at(a, i); }
static void cf_ArrayRemoveAllValues(id a) { ((ns_array_t *)a)->count = 0; }
static void cf_Release(id o) {}
static id cf_RunLoopGetCurrent(void) { return dummy_singleton("NSRunLoop"); }
static id cf_URLCreateFromFileSystemRepresentation(void *alloc, const char *buf, int len, int dir) {
    char *p = malloc(len + 1);
    memcpy(p, buf, len);
    p[len] = 0;
    id u = url_new(ns_str(p));
    free(p);
    return u;
}

// NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, ...) -> [saves/]
static id ns_SearchPath(int dir, int mask, int expand) {
    char p[256];
    snprintf(p, sizeof(p), "%s", DOCS_PATH);
    p[strlen(p) - 1] = 0;
    id a = ns_array();
    ns_array_add(a, ns_str(p));
    return a;
}

// CC_SHA1 (CommonCrypto)
static uint8_t *cc_SHA1(const void *data, uint32_t len, uint8_t *md) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    uint64_t bits = (uint64_t)len * 8;
    uint32_t total = ((len + 8) / 64 + 1) * 64;
    uint8_t *m = calloc(1, total);
    memcpy(m, data, len);
    m[len] = 0x80;
    for (int i = 0; i < 8; i++)
        m[total - 1 - i] = bits >> (8 * i);
#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
    for (uint32_t o = 0; o < total; o += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = m[o + 4 * i] << 24 | m[o + 4 * i + 1] << 16 | m[o + 4 * i + 2] << 8 | m[o + 4 * i + 3];
        for (int i = 16; i < 80; i++)
            w[i] = ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)
                f = (b & c) | (~b & d), k = 0x5A827999;
            else if (i < 40)
                f = b ^ c ^ d, k = 0x6ED9EBA1;
            else if (i < 60)
                f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDC;
            else
                f = b ^ c ^ d, k = 0xCA62C1D6;
            uint32_t t = ROL(a, 5) + f + e + k + w[i];
            e = d, d = c, c = ROL(b, 30), b = a, a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
#undef ROL
    free(m);
    for (int i = 0; i < 20; i++)
        md[i] = h[i / 4] >> (24 - 8 * (i % 4));
    return md;
}

// SystemConfiguration: network always unreachable (offline port)
static void *sc_create(void *a, const void *b) { return calloc(1, 16); }
static int sc_getFlags(void *ref, uint32_t *flags) {
    *flags = 0;
    return 1;
}
static int sc_ok(void) { return 1; }

// dispatch_async(queue, block): run on main loop
static void d_dispatch_async(void *q, void *block) { defer(NULL, NULL, NULL, block, 0); }

// NSString* const symbols (the import address is the variable holding the object)
static id k_kEAGLColorFormatRGBA8, k_kEAGLDrawablePropertyColorFormat, k_kEAGLDrawablePropertyRetainedBacking,
    k_kCFRunLoopDefaultMode, k_kCFRunLoopCommonModes, k_UIKeyboardDidHide, k_MPMoviePreload, k_MPMovieFinish,
    k_MPNowPlayingChanged, k_MPMediaItemPropertyTitle, k_GKAuthChanged;
static void *k_kCFAllocatorDefault;

static void foundation_init_constants(void) {
    main_thread_id = sceKernelGetThreadId();
    k_kEAGLColorFormatRGBA8 = ns_str("EAGLColorFormatRGBA8");
    k_kEAGLDrawablePropertyColorFormat = ns_str("EAGLDrawablePropertyColorFormat");
    k_kEAGLDrawablePropertyRetainedBacking = ns_str("EAGLDrawablePropertyRetainedBacking");
    k_kCFRunLoopDefaultMode = ns_str("kCFRunLoopDefaultMode");
    k_kCFRunLoopCommonModes = ns_str("kCFRunLoopCommonModes");
    k_UIKeyboardDidHide = ns_str("UIKeyboardDidHideNotification");
    k_MPMoviePreload = ns_str("MPMoviePlayerContentPreloadDidFinishNotification");
    k_MPMovieFinish = ns_str("MPMoviePlayerPlaybackDidFinishNotification");
    k_MPNowPlayingChanged = ns_str("MPMusicPlayerControllerNowPlayingItemDidChangeNotification");
    k_MPMediaItemPropertyTitle = ns_str("title");
    k_GKAuthChanged = ns_str("GKPlayerAuthenticationDidChangeNotificationName");
}

#define F(name, fn) {"_" #name, (uintptr_t)(fn), 0}
#define V(name, var) {"_" #name, (uintptr_t)&(var), 1}

const import_entry foundation_imports[] = {
    F(CFAbsoluteTimeGetCurrent, cf_AbsoluteTimeGetCurrent), F(CFArrayCreateMutable, cf_ArrayCreateMutable),
    F(CFArrayAppendValue, cf_ArrayAppendValue), F(CFArrayGetCount, cf_ArrayGetCount),
    F(CFArrayGetValueAtIndex, cf_ArrayGetValueAtIndex), F(CFArrayRemoveAllValues, cf_ArrayRemoveAllValues),
    F(CFRelease, cf_Release), F(CFRunLoopGetCurrent, cf_RunLoopGetCurrent),
    F(CFURLCreateFromFileSystemRepresentation, cf_URLCreateFromFileSystemRepresentation),
    F(NSSearchPathForDirectoriesInDomains, ns_SearchPath), F(CC_SHA1, cc_SHA1),
    F(SCNetworkReachabilityCreateWithAddress, sc_create), F(SCNetworkReachabilityCreateWithName, sc_create),
    F(SCNetworkReachabilityGetFlags, sc_getFlags), F(SCNetworkReachabilityScheduleWithRunLoop, sc_ok),
    F(SCNetworkReachabilitySetCallback, sc_ok), F(SCNetworkReachabilityUnscheduleFromRunLoop, sc_ok),
    F(dispatch_async, d_dispatch_async),
    V(kEAGLColorFormatRGBA8, k_kEAGLColorFormatRGBA8),
    V(kEAGLDrawablePropertyColorFormat, k_kEAGLDrawablePropertyColorFormat),
    V(kEAGLDrawablePropertyRetainedBacking, k_kEAGLDrawablePropertyRetainedBacking),
    V(kCFRunLoopDefaultMode, k_kCFRunLoopDefaultMode), V(kCFRunLoopCommonModes, k_kCFRunLoopCommonModes),
    V(kCFAllocatorDefault, k_kCFAllocatorDefault), V(UIKeyboardDidHideNotification, k_UIKeyboardDidHide),
    V(MPMoviePlayerContentPreloadDidFinishNotification, k_MPMoviePreload),
    V(MPMoviePlayerPlaybackDidFinishNotification, k_MPMovieFinish),
    V(MPMusicPlayerControllerNowPlayingItemDidChangeNotification, k_MPNowPlayingChanged),
    V(MPMediaItemPropertyTitle, k_MPMediaItemPropertyTitle),
    V(GKPlayerAuthenticationDidChangeNotificationName, k_GKAuthChanged),
};
const int foundation_imports_count = sizeof(foundation_imports) / sizeof(foundation_imports[0]);

// Called after objc_rt_init_host (needs NSString class).
void foundation_init(void) {
    foundation_init_constants();
    foundation_ext_init();
}
