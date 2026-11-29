// Foundation / CoreFoundation extensions, included by foundation.c (uses its internal types).
// Generic: binary plists, more NSString / NSArray / NSDictionary methods, NSDate, NSFileManager, NSData,
// NSUserDefaults, locks, NSNull, NSProcessInfo, NSLocale, NSTimeZone, NSValue, NSCharacterSet, NSException,
// and the CFString / CFBundle / CFURL / CFLocale / CFDictionary / CFData / CFNumber C functions.

#include <ctype.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <sys/time.h>

typedef struct {
    uint32_t loc, len;
} ns_range;
#define NS_NOT_FOUND 0x7FFFFFFFu

static id ns_strn(const char *s, size_t n) {
    char *p = malloc(n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    id r = ns_str(p);
    free(p);
    return r;
}
static id ns_mstr(const char *s) {
    id r = ns_str(s);
    *(objc_class **)r = CLS("NSMutableString");
    return r;
}
// Replaces the contents of a (mutable) string object.
static void str_set(id self, char *heap_str) {
    ns_string *o = self;
    o->str = heap_str;
    o->len = strlen(heap_str);
}
// Byte pointer of the UTF-16 index idx (clamped to the end).
static const char *u16_ptr(const char *s, uint32_t idx) {
    const unsigned char *p = (const unsigned char *)s;
    while (idx && *p) {
        uint32_t c = utf8_next(&p);
        idx -= c > 0xFFFF && idx >= 2 ? 2 : 1;
    }
    return (const char *)p;
}
static uint32_t u16_index(const char *s, const char *at) {
    uint32_t n = 0;
    const unsigned char *p = (const unsigned char *)s;
    while ((const char *)p < at && *p)
        n += utf8_next(&p) > 0xFFFF ? 2 : 1;
    return n;
}
static int is_string(id o) { return o && object_isKindOf(o, CLS("NSString")); }

static char *read_file(const char *path, uint32_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc(n + 1);
    if (fread(b, 1, n, f) != (size_t)n) {
        fclose(f);
        free(b);
        return NULL;
    }
    b[n] = 0;
    fclose(f);
    if (size)
        *size = n;
    return b;
}
static int write_file(const char *path, const void *data, uint32_t n) {
    file_cache_invalidate();
    FILE *f = fopen(path, "wb");
    if (!f)
        return 0;
    int ok = fwrite(data, 1, n, f) == n;
    fclose(f);
    return ok;
}

// ---------------------------------------------------------------- NSData

typedef struct {
    objc_class *isa;
    uint8_t *bytes;
    uint32_t len, cap;
} ns_data_t;

static ns_data_t *data_new(objc_class *cls, const void *b, uint32_t n) {
    ns_data_t *d = (ns_data_t *)class_createInstance(cls ? cls : CLS("NSMutableData"));
    d->cap = n ? n : 16;
    d->bytes = calloc(1, d->cap + 1);
    if (b)
        memcpy(d->bytes, b, n);
    d->len = n;
    return d;
}
static void data_append(ns_data_t *d, const void *b, uint32_t n) {
    if (d->len + n > d->cap) {
        d->cap = (d->len + n) * 2;
        d->bytes = realloc(d->bytes, d->cap + 1);
    }
    if (b)
        memcpy(d->bytes + d->len, b, n);
    else
        memset(d->bytes + d->len, 0, n);
    d->len += n;
    d->bytes[d->len] = 0;
}
id ns_data(const void *b, uint32_t n) { return data_new(CLS("NSData"), b, n); }

static id da_data(objc_class *c, SEL s) { return data_new(c, NULL, 0); }
static id da_dataWithBytes(objc_class *c, SEL s, const void *b, uint32_t n) { return data_new(c, b, n); }
static id da_dataWithLength(objc_class *c, SEL s, uint32_t n) {
    ns_data_t *d = data_new(c, NULL, 0);
    data_append(d, NULL, n);
    return d;
}
static id da_dataWithContentsOfFile(objc_class *c, SEL s, id path) {
    uint32_t n;
    char *b = read_file(ns_cstr(path), &n);
    if (!b)
        return NULL;
    ns_data_t *d = (ns_data_t *)class_createInstance(c);
    d->bytes = (uint8_t *)b, d->len = d->cap = n;
    return d;
}
static id da_dataWithData(objc_class *c, SEL s, ns_data_t *o) { return data_new(c, o ? o->bytes : NULL, o ? o->len : 0); }
static id da_initWithBytes(ns_data_t *d, SEL s, const void *b, uint32_t n) {
    d->cap = n ? n : 16;
    d->bytes = calloc(1, d->cap + 1);
    if (b)
        memcpy(d->bytes, b, n);
    d->len = n;
    return d;
}
static id da_initWithContentsOfFile(ns_data_t *d, SEL s, id path) {
    uint32_t n;
    char *b = read_file(ns_cstr(path), &n);
    if (!b)
        return NULL;
    d->bytes = (uint8_t *)b, d->len = d->cap = n;
    return d;
}
static id da_initWithCapacity(ns_data_t *d, SEL s, uint32_t n) { return da_initWithBytes(d, s, NULL, 0); }
static id da_initWithLength(ns_data_t *d, SEL s, uint32_t n) {
    da_initWithBytes(d, s, NULL, 0);
    data_append(d, NULL, n);
    return d;
}
static id da_initWithData(ns_data_t *d, SEL s, ns_data_t *o) {
    return da_initWithBytes(d, s, o ? o->bytes : NULL, o ? o->len : 0);
}
static const void *da_bytes(ns_data_t *d, SEL s) { return d->bytes; }
static uint32_t da_length(ns_data_t *d, SEL s) { return d->len; }
static void da_getBytes(ns_data_t *d, SEL s, void *buf, uint32_t n) { memcpy(buf, d->bytes, n < d->len ? n : d->len); }
static void da_getBytesRange(ns_data_t *d, SEL s, void *buf, uint32_t loc, uint32_t n) {
    if (loc < d->len)
        memcpy(buf, d->bytes + loc, loc + n <= d->len ? n : d->len - loc);
}
static id da_subdata(ns_data_t *d, SEL s, uint32_t loc, uint32_t n) {
    return data_new(CLS("NSData"), loc < d->len ? d->bytes + loc : NULL, loc + n <= d->len ? n : 0);
}
static void da_appendBytes(ns_data_t *d, SEL s, const void *b, uint32_t n) { data_append(d, b, n); }
static void da_appendData(ns_data_t *d, SEL s, ns_data_t *o) {
    if (o)
        data_append(d, o->bytes, o->len);
}
static void da_setLength(ns_data_t *d, SEL s, uint32_t n) {
    if (n > d->len)
        data_append(d, NULL, n - d->len);
    else
        d->len = n;
}
static void da_setData(ns_data_t *d, SEL s, ns_data_t *o) {
    d->len = 0;
    da_appendData(d, s, o);
}
static int da_writeToFile(ns_data_t *d, SEL s, id path, int atomic) { return write_file(ns_cstr(path), d->bytes, d->len); }
static int da_isEqualToData(ns_data_t *d, SEL s, ns_data_t *o) {
    return o && o->len == d->len && !memcmp(o->bytes, d->bytes, d->len);
}
static id da_copy(ns_data_t *d, SEL s) { return data_new(CLS("NSData"), d->bytes, d->len); }
static id da_mutableCopy(ns_data_t *d, SEL s) { return data_new(CLS("NSMutableData"), d->bytes, d->len); }
static const host_method nsdata_i[] = {
    {"initWithBytes:length:", da_initWithBytes}, {"initWithBytesNoCopy:length:", da_initWithBytes},
    {"initWithBytesNoCopy:length:freeWhenDone:", da_initWithBytes}, {"initWithContentsOfFile:", da_initWithContentsOfFile},
    {"initWithCapacity:", da_initWithCapacity}, {"initWithLength:", da_initWithLength}, {"initWithData:", da_initWithData},
    {"bytes", da_bytes}, {"mutableBytes", da_bytes}, {"length", da_length}, {"getBytes:length:", da_getBytes},
    {"getBytes:", da_getBytes}, {"getBytes:range:", da_getBytesRange}, {"subdataWithRange:", da_subdata},
    {"appendBytes:length:", da_appendBytes}, {"appendData:", da_appendData}, {"setLength:", da_setLength},
    {"increaseLengthBy:", da_appendBytes}, {"setData:", da_setData},
    {"writeToFile:atomically:", da_writeToFile}, {"isEqualToData:", da_isEqualToData}, {"isEqual:", da_isEqualToData},
    {"copy", da_copy}, {"mutableCopy", da_mutableCopy}, {NULL, NULL}};
static const host_method nsdata_c[] = {
    {"data", da_data}, {"dataWithBytes:length:", da_dataWithBytes}, {"dataWithBytesNoCopy:length:", da_dataWithBytes},
    {"dataWithBytesNoCopy:length:freeWhenDone:", da_dataWithBytes}, {"dataWithContentsOfFile:", da_dataWithContentsOfFile},
    {"dataWithLength:", da_dataWithLength}, {"dataWithCapacity:", da_data}, {"dataWithData:", da_dataWithData},
    {NULL, NULL}};

// ---------------------------------------------------------------- NSDate

typedef struct {
    objc_class *isa;
    double t; // seconds since 2001-01-01
} ns_date_t;
#define UNIX_TO_REF 978307200.0

static double now_ref(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6 - UNIX_TO_REF;
}
static id date_new(double t) {
    ns_date_t *d = (ns_date_t *)class_createInstance(CLS("NSDate"));
    d->t = t;
    return d;
}
static double dbl(uint32_t lo, uint32_t hi) {
    union { uint32_t w[2]; double d; } v = {{lo, hi}};
    return v.d;
}
static id dt_date(id c, SEL s) { return date_new(now_ref()); }
static id dt_dateWithTimeIntervalSinceNow(id c, SEL s, uint32_t lo, uint32_t hi) { return date_new(now_ref() + dbl(lo, hi)); }
static id dt_dateWithTimeIntervalSince1970(id c, SEL s, uint32_t lo, uint32_t hi) { return date_new(dbl(lo, hi) - UNIX_TO_REF); }
static id dt_dateWithTimeIntervalSinceReferenceDate(id c, SEL s, uint32_t lo, uint32_t hi) { return date_new(dbl(lo, hi)); }
static id dt_distantFuture(id c, SEL s) { return date_new(63113904000.0); }
static id dt_distantPast(id c, SEL s) { return date_new(-63114076800.0); }
static id dt_init(ns_date_t *d, SEL s) {
    d->t = now_ref();
    return d;
}
static id dt_initWithTimeIntervalSinceNow(ns_date_t *d, SEL s, uint32_t lo, uint32_t hi) {
    d->t = now_ref() + dbl(lo, hi);
    return d;
}
static id dt_initWithTimeIntervalSince1970(ns_date_t *d, SEL s, uint32_t lo, uint32_t hi) {
    d->t = dbl(lo, hi) - UNIX_TO_REF;
    return d;
}
static id dt_initWithTimeIntervalSinceReferenceDate(ns_date_t *d, SEL s, uint32_t lo, uint32_t hi) {
    d->t = dbl(lo, hi);
    return d;
}
SOFTFP static double dt_timeIntervalSince1970(ns_date_t *d, SEL s) { return d->t + UNIX_TO_REF; }
SOFTFP static double dt_timeIntervalSinceReferenceDate(ns_date_t *d, SEL s) { return d->t; }
SOFTFP static double dt_timeIntervalSinceNow(ns_date_t *d, SEL s) { return d->t - now_ref(); }
SOFTFP static double dt_timeIntervalSinceDate(ns_date_t *d, SEL s, ns_date_t *o) { return o ? d->t - o->t : 0; }
SOFTFP static double dt_classTimeIntervalSinceReferenceDate(id c, SEL s) { return now_ref(); }
static id dt_dateByAddingTimeInterval(ns_date_t *d, SEL s, uint32_t lo, uint32_t hi) { return date_new(d->t + dbl(lo, hi)); }
static int dt_compare(ns_date_t *d, SEL s, ns_date_t *o) { return !o ? 1 : d->t < o->t ? -1 : d->t > o->t ? 1 : 0; }
static int dt_isEqual(ns_date_t *d, SEL s, ns_date_t *o) {
    return o && object_isKindOf((id)o, CLS("NSDate")) && o->t == d->t;
}
static id dt_earlier(ns_date_t *d, SEL s, ns_date_t *o) { return !o || d->t <= o->t ? (id)d : (id)o; }
static id dt_later(ns_date_t *d, SEL s, ns_date_t *o) { return !o || d->t >= o->t ? (id)d : (id)o; }
static id dt_description(ns_date_t *d, SEL s) {
    time_t t = (time_t)(d->t + UNIX_TO_REF);
    struct tm tm;
    gmtime_r(&t, &tm);
    char b[64];
    strftime(b, sizeof(b), "%Y-%m-%d %H:%M:%S +0000", &tm);
    return ns_str(b);
}
static const host_method nsdate_i[] = {
    {"init", dt_init}, {"initWithTimeIntervalSinceNow:", dt_initWithTimeIntervalSinceNow},
    {"initWithTimeIntervalSince1970:", dt_initWithTimeIntervalSince1970},
    {"initWithTimeIntervalSinceReferenceDate:", dt_initWithTimeIntervalSinceReferenceDate},
    {"timeIntervalSince1970", dt_timeIntervalSince1970}, {"timeIntervalSinceReferenceDate", dt_timeIntervalSinceReferenceDate},
    {"timeIntervalSinceNow", dt_timeIntervalSinceNow}, {"timeIntervalSinceDate:", dt_timeIntervalSinceDate},
    {"dateByAddingTimeInterval:", dt_dateByAddingTimeInterval}, {"addTimeInterval:", dt_dateByAddingTimeInterval},
    {"compare:", dt_compare}, {"isEqual:", dt_isEqual}, {"isEqualToDate:", dt_isEqual},
    {"earlierDate:", dt_earlier}, {"laterDate:", dt_later}, {"description", dt_description}, {NULL, NULL}};
static const host_method nsdate_c[] = {
    {"date", dt_date}, {"dateWithTimeIntervalSinceNow:", dt_dateWithTimeIntervalSinceNow},
    {"dateWithTimeIntervalSince1970:", dt_dateWithTimeIntervalSince1970},
    {"dateWithTimeIntervalSinceReferenceDate:", dt_dateWithTimeIntervalSinceReferenceDate},
    {"distantFuture", dt_distantFuture}, {"distantPast", dt_distantPast},
    {"timeIntervalSinceReferenceDate", dt_classTimeIntervalSinceReferenceDate}, {NULL, NULL}};

// ---------------------------------------------------------------- binary property lists (bplist00)

typedef struct {
    const uint8_t *b;
    uint32_t n;
    int osize, rsize;
    uint32_t nobj, top, otab;
} bplist;

static uint64_t be_uint(const uint8_t *p, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++)
        v = v << 8 | p[i];
    return v;
}
static uint32_t bp_offset(bplist *bp, uint32_t ref) {
    return (uint32_t)be_uint(bp->b + bp->otab + ref * bp->osize, bp->osize);
}
static uint32_t bp_count(bplist *bp, uint32_t *off, int lo) {
    if (lo != 0xF)
        return lo;
    uint8_t m = bp->b[*off];
    int sz = 1 << (m & 0xF);
    uint32_t c = (uint32_t)be_uint(bp->b + *off + 1, sz);
    *off += 1 + sz;
    return c;
}
static id bp_obj(bplist *bp, uint32_t ref, int depth) {
    if (ref >= bp->nobj || depth > 64)
        return NULL;
    uint32_t off = bp_offset(bp, ref);
    if (off >= bp->n)
        return NULL;
    uint8_t m = bp->b[off++];
    int hi = m >> 4, lo = m & 0xF;
    switch (hi) {
    case 0x0:
        return lo == 8 || lo == 9 ? n_numberWithBool(NULL, NULL, lo == 9) : NULL;
    case 0x1: {
        ns_number_t *n = num_new();
        int sz = 1 << lo;
        int64_t v = (int64_t)be_uint(bp->b + off, sz);
        n->i = v, n->d = (double)v;
        return n;
    }
    case 0x2: {
        ns_number_t *n = num_new();
        n->is_float = 1;
        if (lo == 2) {
            uint32_t w = (uint32_t)be_uint(bp->b + off, 4);
            float f;
            memcpy(&f, &w, 4);
            n->d = f;
        } else {
            uint64_t w = be_uint(bp->b + off, 8);
            memcpy(&n->d, &w, 8);
        }
        n->i = (long long)n->d;
        return n;
    }
    case 0x3: {
        uint64_t w = be_uint(bp->b + off, 8);
        double d;
        memcpy(&d, &w, 8);
        return date_new(d);
    }
    case 0x4: {
        uint32_t c = bp_count(bp, &off, lo);
        return data_new(CLS("NSData"), bp->b + off, c);
    }
    case 0x5: {
        uint32_t c = bp_count(bp, &off, lo);
        return ns_strn((const char *)bp->b + off, c);
    }
    case 0x6: { // UTF-16BE -> UTF-8
        uint32_t c = bp_count(bp, &off, lo);
        char *o = malloc(c * 3 + 1), *q = o;
        for (uint32_t i = 0; i < c; i++) {
            uint32_t u = be_uint(bp->b + off + i * 2, 2);
            if (u >= 0xD800 && u < 0xDC00 && i + 1 < c) {
                uint32_t u2 = be_uint(bp->b + off + (i + 1) * 2, 2);
                u = 0x10000 + ((u - 0xD800) << 10) + (u2 - 0xDC00);
                i++;
            }
            if (u < 0x80)
                *q++ = u;
            else if (u < 0x800)
                *q++ = 0xC0 | u >> 6, *q++ = 0x80 | (u & 0x3F);
            else if (u < 0x10000)
                *q++ = 0xE0 | u >> 12, *q++ = 0x80 | ((u >> 6) & 0x3F), *q++ = 0x80 | (u & 0x3F);
            else
                *q++ = 0xF0 | u >> 18, *q++ = 0x80 | ((u >> 12) & 0x3F), *q++ = 0x80 | ((u >> 6) & 0x3F),
                *q++ = 0x80 | (u & 0x3F);
        }
        *q = 0;
        id r = ns_str(o);
        free(o);
        return r;
    }
    case 0x8: { // UID
        ns_number_t *n = num_new();
        n->i = (long long)be_uint(bp->b + off, lo + 1);
        n->d = (double)n->i;
        return n;
    }
    case 0xA:
    case 0xC: {
        uint32_t c = bp_count(bp, &off, lo);
        ns_array_t *a = arr_new(CLS(hi == 0xA ? "NSMutableArray" : "NSMutableSet"));
        for (uint32_t i = 0; i < c; i++) {
            id o = bp_obj(bp, (uint32_t)be_uint(bp->b + off + i * bp->rsize, bp->rsize), depth + 1);
            if (o)
                arr_add(a, o);
        }
        return a;
    }
    case 0xD: {
        uint32_t c = bp_count(bp, &off, lo);
        ns_dict_t *d = (ns_dict_t *)class_createInstance(CLS("NSMutableDictionary"));
        for (uint32_t i = 0; i < c; i++) {
            id k = bp_obj(bp, (uint32_t)be_uint(bp->b + off + i * bp->rsize, bp->rsize), depth + 1);
            id v = bp_obj(bp, (uint32_t)be_uint(bp->b + off + (c + i) * bp->rsize, bp->rsize), depth + 1);
            if (k)
                dict_set(d, k, v);
        }
        return d;
    }
    }
    return NULL;
}
// Parses a binary plist; returns NULL for other formats (XML plists are logged).
id ns_plist_parse(const void *data, uint32_t n) {
    const uint8_t *b = data;
    if (n < 40 || memcmp(b, "bplist00", 8)) {
        if (n > 5 && !memcmp(b, "<?xml", 5))
            l_warn("plist: XML plists not supported");
        return NULL;
    }
    const uint8_t *t = b + n - 32;
    bplist bp = {b, n, t[6], t[7], (uint32_t)be_uint(t + 8, 8), (uint32_t)be_uint(t + 16, 8), (uint32_t)be_uint(t + 24, 8)};
    return bp_obj(&bp, bp.top, 0);
}
id ns_plist_from_file(const char *path) {
    uint32_t n;
    char *b = read_file(path, &n);
    if (!b)
        return NULL;
    id r = ns_plist_parse(b, n);
    free(b);
    if (!r)
        l_warn("plist: could not parse %s", path);
    return r;
}

// ---------------------------------------------------------------- NSString (more)

static id sx_lowercase(id self, SEL s) {
    char *p = strdup(ns_cstr(self));
    for (char *q = p; *q; q++)
        *q = tolower((unsigned char)*q);
    id r = ns_str(p);
    free(p);
    return r;
}
static id sx_uppercase(id self, SEL s) {
    char *p = strdup(ns_cstr(self));
    for (char *q = p; *q; q++)
        *q = toupper((unsigned char)*q);
    id r = ns_str(p);
    free(p);
    return r;
}
static id sx_capitalized(id self, SEL s) {
    char *p = strdup(ns_cstr(self));
    int start = 1;
    for (char *q = p; *q; q++) {
        *q = start ? toupper((unsigned char)*q) : tolower((unsigned char)*q);
        start = isspace((unsigned char)*q);
    }
    id r = ns_str(p);
    free(p);
    return r;
}
static id sx_components(id self, SEL s, id sep) {
    const char *str = ns_cstr(self), *sp = ns_cstr(sep);
    size_t sl = strlen(sp);
    id a = ns_array();
    if (!sl) {
        ns_array_add(a, ns_str(str));
        return a;
    }
    const char *p;
    while ((p = strstr(str, sp))) {
        ns_array_add(a, ns_strn(str, p - str));
        str = p + sl;
    }
    ns_array_add(a, ns_str(str));
    return a;
}
static id sx_substringFromIndex(id self, SEL s, uint32_t i) { return ns_str(u16_ptr(ns_cstr(self), i)); }
static id sx_substringToIndex(id self, SEL s, uint32_t i) {
    const char *str = ns_cstr(self);
    return ns_strn(str, u16_ptr(str, i) - str);
}
static id sx_substringWithRange(id self, SEL s, uint32_t loc, uint32_t len) {
    const char *a = u16_ptr(ns_cstr(self), loc), *b = u16_ptr(a, len);
    return ns_strn(a, b - a);
}
static const char *find_str(const char *hay, const char *needle, uint32_t opts) {
    size_t nl = strlen(needle);
    if (!nl)
        return NULL;
    int ci = opts & 1, back = opts & 4, anchored = opts & 8;
    size_t hl = strlen(hay);
    if (nl > hl)
        return NULL;
    if (anchored) {
        const char *p = back ? hay + hl - nl : hay;
        return (ci ? strncasecmp(p, needle, nl) : strncmp(p, needle, nl)) ? NULL : p;
    }
    if (back) {
        for (const char *p = hay + hl - nl; p >= hay; p--)
            if (!(ci ? strncasecmp(p, needle, nl) : strncmp(p, needle, nl)))
                return p;
        return NULL;
    }
    for (const char *p = hay; *p; p++)
        if (!(ci ? strncasecmp(p, needle, nl) : strncmp(p, needle, nl)))
            return p;
    return NULL;
}
static void range_in(ns_range *r, const char *base, const char *from, id needle, uint32_t opts) {
    const char *p = find_str(from, ns_cstr(needle), opts);
    if (!p)
        *r = (ns_range){NS_NOT_FOUND, 0};
    else
        *r = (ns_range){u16_index(base, p), utf16_len(ns_cstr(needle))};
}
static void sx_rangeOfString(ns_range *r, id self, SEL s, id needle) { range_in(r, ns_cstr(self), ns_cstr(self), needle, 0); }
static void sx_rangeOfStringOptions(ns_range *r, id self, SEL s, id needle, uint32_t opts) {
    range_in(r, ns_cstr(self), ns_cstr(self), needle, opts);
}
static void sx_rangeOfStringOptionsRange(ns_range *r, id self, SEL s, id needle, uint32_t opts, uint32_t loc, uint32_t len) {
    const char *base = ns_cstr(self), *a = u16_ptr(base, loc), *b = u16_ptr(a, len);
    char *sub = strndup(a, b - a);
    const char *p = find_str(sub, ns_cstr(needle), opts);
    *r = p ? (ns_range){loc + u16_index(sub, p), utf16_len(ns_cstr(needle))} : (ns_range){NS_NOT_FOUND, 0};
    free(sub);
}
static int sx_hasSuffix(id self, SEL s, id suf) {
    const char *a = ns_cstr(self), *b = ns_cstr(suf);
    size_t la = strlen(a), lb = strlen(b);
    return lb <= la && !strcmp(a + la - lb, b);
}
static uint32_t sx_characterAtIndex(id self, SEL s, uint32_t i) {
    const unsigned char *p = (const unsigned char *)u16_ptr(ns_cstr(self), i);
    return *p ? utf8_next(&p) & 0xFFFF : 0;
}
static void sx_getCharacters(id self, SEL s, uint16_t *buf, uint32_t loc, uint32_t len) {
    const unsigned char *p = (const unsigned char *)u16_ptr(ns_cstr(self), loc);
    for (uint32_t i = 0; i < len && *p; i++)
        buf[i] = utf8_next(&p) & 0xFFFF;
}
static void sx_getCharactersAll(id self, SEL s, uint16_t *buf) {
    sx_getCharacters(self, s, buf, 0, utf16_len(ns_cstr(self)));
}
static id sx_deletingLastPathComponent(id self, SEL s) {
    const char *str = ns_cstr(self), *sl = strrchr(str, '/');
    if (!sl)
        return ns_str("");
    if (sl == str)
        return ns_str("/");
    return ns_strn(str, sl - str);
}
static id sx_deletingPathExtension(id self, SEL s) {
    const char *str = ns_cstr(self), *dot = strrchr(str, '.'), *sl = strrchr(str, '/');
    if (!dot || (sl && dot < sl))
        return self;
    return ns_strn(str, dot - str);
}
static id sx_appendingPathExtension(id self, SEL s, id ext) {
    char *p;
    asprintf(&p, "%s.%s", ns_cstr(self), ns_cstr(ext));
    id r = ns_str(p);
    free(p);
    return r;
}
static id sx_pathComponents(id self, SEL s) {
    const char *str = ns_cstr(self);
    id a = ns_array();
    if (*str == '/')
        ns_array_add(a, ns_str("/"));
    char *dup = strdup(str), *save, *tok;
    for (tok = strtok_r(dup, "/", &save); tok; tok = strtok_r(NULL, "/", &save))
        ns_array_add(a, ns_str(tok));
    free(dup);
    return a;
}
static int sx_isAbsolutePath(id self, SEL s) {
    const char *p = ns_cstr(self);
    return *p == '/' || strchr(p, ':') != NULL;
}
static id sx_appendingFormat(id self, SEL s, id fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    id f = format_v(ns_cstr(fmt), ap);
    va_end(ap);
    char *p;
    asprintf(&p, "%s%s", ns_cstr(self), ns_cstr(f));
    id r = ns_str(p);
    free(p);
    return r;
}
static id sx_trimming(id self, SEL s, id set) {
    const char *a = ns_cstr(self), *b = a + strlen(a);
    while (*a && isspace((unsigned char)*a))
        a++;
    while (b > a && isspace((unsigned char)b[-1]))
        b--;
    return ns_strn(a, b - a);
}
static long long sx_longLongValue(id self, SEL s) { return atoll(ns_cstr(self)); }
static id sx_initWithString(id self, SEL s, id o) { return s_initWithUTF8String(self, s, ns_cstr(o)); }
static id sx_initWithCString(id self, SEL s, const char *c, int enc) { return s_initWithUTF8String(self, s, c); }
static id sx_initWithBytes(id self, SEL s, const char *b, uint32_t n, int enc) {
    if (enc == 10 || enc == 0x90000100 || enc == 0x94000100) { // UTF-16 (LE)
        char *o = malloc(n * 2 + 1), *q = o;
        for (uint32_t i = 0; i + 1 < n; i += 2) {
            uint32_t u = (uint8_t)b[i] | (uint8_t)b[i + 1] << 8;
            if (i == 0 && u == 0xFEFF)
                continue;
            if (u < 0x80)
                *q++ = u;
            else if (u < 0x800)
                *q++ = 0xC0 | u >> 6, *q++ = 0x80 | (u & 0x3F);
            else
                *q++ = 0xE0 | u >> 12, *q++ = 0x80 | ((u >> 6) & 0x3F), *q++ = 0x80 | (u & 0x3F);
        }
        *q = 0;
        str_set(self, o);
        return self;
    }
    str_set(self, strndup(b, n));
    return self;
}
static id sx_initWithData(id self, SEL s, ns_data_t *d, int enc) {
    return d ? sx_initWithBytes(self, s, (const char *)d->bytes, d->len, enc) : s_initWithUTF8String(self, s, "");
}
static id sx_initWithContentsOfFile(id self, SEL s, id path, int enc, id *err) {
    uint32_t n;
    char *b = read_file(ns_cstr(path), &n);
    if (!b) {
        if (err)
            *err = NULL;
        return NULL;
    }
    sx_initWithBytes(self, s, b, n, enc);
    free(b);
    return self;
}
static id sx_initWithContentsOfFile1(id self, SEL s, id path) { return sx_initWithContentsOfFile(self, s, path, 4, NULL); }
static id sx_stringWithContentsOfFile(objc_class *c, SEL s, id path, int enc, id *err) {
    return sx_initWithContentsOfFile(class_createInstance(c), s, path, enc, err);
}
static id sx_stringWithContentsOfFile1(objc_class *c, SEL s, id path) {
    return sx_initWithContentsOfFile(class_createInstance(c), s, path, 4, NULL);
}
static id sx_stringWithCharacters(objc_class *c, SEL s, const uint16_t *u, uint32_t n) {
    id o = class_createInstance(c);
    return sx_initWithBytes(o, s, (const char *)u, n * 2, 10);
}
static id sx_initWithCharacters(id self, SEL s, const uint16_t *u, uint32_t n) {
    return sx_initWithBytes(self, s, (const char *)u, n * 2, 10);
}
static id sx_dataUsingEncoding(id self, SEL s, int enc) { return ns_data(ns_cstr(self), strlen(ns_cstr(self))); }
static uint32_t sx_lengthOfBytes(id self, SEL s, int enc) { return strlen(ns_cstr(self)); }
static int sx_writeToFile(id self, SEL s, id path, int atomic, int enc, id *err) {
    return write_file(ns_cstr(path), ns_cstr(self), strlen(ns_cstr(self)));
}
static id sx_copy(id self, SEL s) { return ns_str(ns_cstr(self)); }
static id sx_mutableCopy(id self, SEL s) { return ns_mstr(ns_cstr(self)); }
static id sx_self(id self, SEL s) { return self; }
static id sx_self1(id self, SEL s, int enc) { return self; }
static int sx_caseInsensitiveCompare(id self, SEL s, id o) { return s_compareOptions(self, s, o, 1); }
static id sx_stringByPaddingToLength(id self, SEL s, uint32_t len, id pad, uint32_t idx) {
    const char *a = ns_cstr(self), *p = ns_cstr(pad);
    size_t al = strlen(a), pl = strlen(p);
    char *o = malloc(len + 1);
    for (uint32_t i = 0; i < len; i++)
        o[i] = i < al ? a[i] : pl ? p[(i - al + idx) % pl] : ' ';
    o[len] = 0;
    id r = ns_str(o);
    free(o);
    return r;
}
static id sx_pathWithComponents(objc_class *c, SEL s, id arr) {
    char buf[1024] = "";
    for (uint32_t i = 0; i < ns_array_count(arr); i++) {
        const char *comp = ns_cstr(ns_array_at(arr, i));
        size_t l = strlen(buf);
        if (l && buf[l - 1] != '/')
            strncat(buf, "/", sizeof(buf) - l - 1);
        strncat(buf, comp, sizeof(buf) - strlen(buf) - 1);
    }
    return ns_str(buf);
}

// NSMutableString
static void ms_append(id self, SEL s, id o) {
    char *p;
    asprintf(&p, "%s%s", ns_cstr(self), ns_cstr(o));
    str_set(self, p);
}
static void ms_appendFormat(id self, SEL s, id fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    id f = format_v(ns_cstr(fmt), ap);
    va_end(ap);
    ms_append(self, s, f);
}
static void ms_setString(id self, SEL s, id o) { str_set(self, strdup(ns_cstr(o))); }
static void ms_insert(id self, SEL s, id o, uint32_t idx) {
    const char *a = ns_cstr(self), *at = u16_ptr(a, idx);
    char *p;
    asprintf(&p, "%.*s%s%s", (int)(at - a), a, ns_cstr(o), at);
    str_set(self, p);
}
static void ms_delete(id self, SEL s, uint32_t loc, uint32_t len) {
    const char *a = ns_cstr(self), *x = u16_ptr(a, loc), *y = u16_ptr(x, len);
    char *p;
    asprintf(&p, "%.*s%s", (int)(x - a), a, y);
    str_set(self, p);
}
static void ms_replaceInRange(id self, SEL s, uint32_t loc, uint32_t len, id o) {
    const char *a = ns_cstr(self), *x = u16_ptr(a, loc), *y = u16_ptr(x, len);
    char *p;
    asprintf(&p, "%.*s%s%s", (int)(x - a), a, ns_cstr(o), y);
    str_set(self, p);
}
static uint32_t ms_replaceOccurrences(id self, SEL s, id target, id repl, uint32_t opts, uint32_t loc, uint32_t len) {
    id r = s_stringByReplacing(self, s, target, repl);
    uint32_t changed = strcmp(ns_cstr(r), ns_cstr(self)) != 0;
    str_set(self, strdup(ns_cstr(r)));
    return changed;
}
static id ms_stringWithCapacity(objc_class *c, SEL s, uint32_t n) { return ns_mstr(""); }
static id ms_initWithCapacity(id self, SEL s, uint32_t n) { return s_initWithUTF8String(self, s, ""); }

typedef struct ns_charset_s ns_charset_fwd;
static id sx_trimmingSet(id self, SEL s, struct ns_charset_s *set);
static void sx_rangeOfCharacterFromSet(ns_range *r, id self, SEL s, struct ns_charset_s *set);
static id sx_componentsSeparatedBySet(id self, SEL s, struct ns_charset_s *set);
static const host_method nsstring_ext_i[] = {
    {"lowercaseString", sx_lowercase}, {"uppercaseString", sx_uppercase}, {"capitalizedString", sx_capitalized},
    {"componentsSeparatedByString:", sx_components}, {"substringFromIndex:", sx_substringFromIndex},
    {"substringToIndex:", sx_substringToIndex}, {"substringWithRange:", sx_substringWithRange},
    {"rangeOfString:", sx_rangeOfString}, {"rangeOfString:options:", sx_rangeOfStringOptions},
    {"rangeOfString:options:range:", sx_rangeOfStringOptionsRange}, {"hasSuffix:", sx_hasSuffix},
    {"characterAtIndex:", sx_characterAtIndex}, {"getCharacters:range:", sx_getCharacters},
    {"getCharacters:", sx_getCharactersAll},
    {"stringByDeletingLastPathComponent", sx_deletingLastPathComponent},
    {"stringByDeletingPathExtension", sx_deletingPathExtension},
    {"stringByAppendingPathExtension:", sx_appendingPathExtension}, {"pathComponents", sx_pathComponents},
    {"isAbsolutePath", sx_isAbsolutePath}, {"stringByExpandingTildeInPath", sx_self},
    {"stringByStandardizingPath", sx_self}, {"stringByResolvingSymlinksInPath", sx_self},
    {"stringByAppendingFormat:", sx_appendingFormat},
    {"stringByTrimmingCharactersInSet:", sx_trimmingSet},
    {"rangeOfCharacterFromSet:", sx_rangeOfCharacterFromSet},
    {"componentsSeparatedByCharactersInSet:", sx_componentsSeparatedBySet}, {"longLongValue", sx_longLongValue},
    {"unsignedIntValue", s_intValue}, {"unsignedIntegerValue", s_intValue},
    {"initWithString:", sx_initWithString}, {"initWithCString:encoding:", sx_initWithCString},
    {"initWithCString:", sx_initWithString}, {"initWithBytes:length:encoding:", sx_initWithBytes},
    {"initWithBytesNoCopy:length:encoding:freeWhenDone:", sx_initWithBytes},
    {"initWithData:encoding:", sx_initWithData}, {"initWithContentsOfFile:encoding:error:", sx_initWithContentsOfFile},
    {"initWithContentsOfFile:usedEncoding:error:", sx_initWithContentsOfFile},
    {"initWithContentsOfFile:", sx_initWithContentsOfFile1}, {"initWithCharacters:length:", sx_initWithCharacters},
    {"dataUsingEncoding:", sx_dataUsingEncoding}, {"dataUsingEncoding:allowLossyConversion:", sx_dataUsingEncoding},
    {"lengthOfBytesUsingEncoding:", sx_lengthOfBytes}, {"maximumLengthOfBytesUsingEncoding:", sx_lengthOfBytes},
    {"writeToFile:atomically:encoding:error:", sx_writeToFile}, {"writeToFile:atomically:", sx_writeToFile},
    {"copy", sx_copy}, {"mutableCopy", sx_mutableCopy},
    {"caseInsensitiveCompare:", sx_caseInsensitiveCompare}, {"localizedCaseInsensitiveCompare:", sx_caseInsensitiveCompare},
    {"localizedCompare:", s_compare},
    {"stringByAddingPercentEscapesUsingEncoding:", sx_self1}, {"stringByReplacingPercentEscapesUsingEncoding:", sx_self1},
    {"stringByPaddingToLength:withString:startingAtIndex:", sx_stringByPaddingToLength},
    {"appendString:", ms_append}, {"appendFormat:", ms_appendFormat}, {"setString:", ms_setString},
    {"insertString:atIndex:", ms_insert}, {"deleteCharactersInRange:", ms_delete},
    {"replaceCharactersInRange:withString:", ms_replaceInRange},
    {"replaceOccurrencesOfString:withString:options:range:", ms_replaceOccurrences},
    {"initWithCapacity:", ms_initWithCapacity}, {NULL, NULL}};
static const host_method nsstring_ext_c[] = {
    {"stringWithContentsOfFile:encoding:error:", sx_stringWithContentsOfFile},
    {"stringWithContentsOfFile:usedEncoding:error:", sx_stringWithContentsOfFile},
    {"stringWithContentsOfFile:", sx_stringWithContentsOfFile1}, {"stringWithCharacters:length:", sx_stringWithCharacters},
    {"stringWithCapacity:", ms_stringWithCapacity}, {"pathWithComponents:", sx_pathWithComponents}, {NULL, NULL}};

// ---------------------------------------------------------------- NSArray / NSSet (more)

static id ax_componentsJoined(ns_array_t *a, SEL s, id sep) {
    size_t total = 1, sl = strlen(ns_cstr(sep));
    for (uint32_t i = 0; i < a->count; i++)
        total += strlen(ns_cstr(msg(a->items[i], "description") ? (id)msg(a->items[i], "description") : NULL)) + sl;
    char *o = calloc(1, total);
    for (uint32_t i = 0; i < a->count; i++) {
        if (i)
            strcat(o, ns_cstr(sep));
        strcat(o, ns_cstr((id)msg(a->items[i], "description")));
    }
    id r = ns_str(o);
    free(o);
    return r;
}
static id ax_firstObject(ns_array_t *a, SEL s) { return a->count ? a->items[0] : NULL; }
static void ax_addObjectsFromArray(ns_array_t *a, SEL s, ns_array_t *o) {
    for (uint32_t i = 0; o && i < o->count; i++)
        arr_add(a, o->items[i]);
}
static id ax_arrayByAddingObject(ns_array_t *a, SEL s, id o) {
    ns_array_t *r = arr_new(CLS("NSArray"));
    ax_addObjectsFromArray(r, s, a);
    arr_add(r, o);
    return r;
}
static id ax_arrayByAddingObjectsFromArray(ns_array_t *a, SEL s, ns_array_t *o) {
    ns_array_t *r = arr_new(CLS("NSArray"));
    ax_addObjectsFromArray(r, s, a);
    ax_addObjectsFromArray(r, s, o);
    return r;
}
static void ax_replace(ns_array_t *a, SEL s, uint32_t i, id o) {
    if (i < a->count)
        a->items[i] = o;
}
static void ax_exchange(ns_array_t *a, SEL s, uint32_t i, uint32_t j) {
    if (i < a->count && j < a->count) {
        id t = a->items[i];
        a->items[i] = a->items[j];
        a->items[j] = t;
    }
}
static void ax_removeLast(ns_array_t *a, SEL s) {
    if (a->count)
        a->count--;
}
static void ax_setArray(ns_array_t *a, SEL s, ns_array_t *o) {
    a->count = 0;
    ax_addObjectsFromArray(a, s, o);
}
static id ax_subarray(ns_array_t *a, SEL s, uint32_t loc, uint32_t len) {
    ns_array_t *r = arr_new(CLS("NSArray"));
    for (uint32_t i = loc; i < loc + len && i < a->count; i++)
        arr_add(r, a->items[i]);
    return r;
}
static void ax_makePerform(ns_array_t *a, SEL s, SEL sel) {
    for (uint32_t i = 0; i < a->count; i++)
        msg4(a->items[i], sel, 0, 0, 0, 0);
}
static void ax_makePerform1(ns_array_t *a, SEL s, SEL sel, id o) {
    for (uint32_t i = 0; i < a->count; i++)
        msg4(a->items[i], sel, (uint32_t)o, 0, 0, 0);
}
static SEL sort_sel;
static int sort_cmp(const void *x, const void *y) { return (int)msg4(*(id *)x, sort_sel, (uint32_t) * (id *)y, 0, 0, 0); }
static id ax_sortedUsingSelector(ns_array_t *a, SEL s, SEL sel) {
    ns_array_t *r = arr_new(CLS("NSMutableArray"));
    ax_addObjectsFromArray(r, s, a);
    sort_sel = sel;
    if (r->count > 1)
        qsort(r->items, r->count, sizeof(id), sort_cmp);
    return r;
}
static void ax_sortUsingSelector(ns_array_t *a, SEL s, SEL sel) {
    sort_sel = sel;
    if (a->count > 1)
        qsort(a->items, a->count, sizeof(id), sort_cmp);
}
static void *sort_fn, *sort_ctx;
static int sort_cmp_fn(const void *x, const void *y) {
    return (int)call_guest(sort_fn, (uint32_t) * (id *)x, (uint32_t) * (id *)y, (uint32_t)sort_ctx, 0);
}
static id ax_sortedUsingFunction(ns_array_t *a, SEL s, void *fn, void *ctx) {
    ns_array_t *r = arr_new(CLS("NSMutableArray"));
    ax_addObjectsFromArray(r, s, a);
    sort_fn = fn, sort_ctx = ctx;
    if (r->count > 1)
        qsort(r->items, r->count, sizeof(id), sort_cmp_fn);
    return r;
}
static void ax_sortUsingFunction(ns_array_t *a, SEL s, void *fn, void *ctx) {
    sort_fn = fn, sort_ctx = ctx;
    if (a->count > 1)
        qsort(a->items, a->count, sizeof(id), sort_cmp_fn);
}
static uint32_t ax_indexOfIdentical(ns_array_t *a, SEL s, id o) {
    for (uint32_t i = 0; i < a->count; i++)
        if (a->items[i] == o)
            return i;
    return NS_NOT_FOUND;
}
static int ax_isEqualToArray(ns_array_t *a, SEL s, ns_array_t *o) {
    if (!o || o->count != a->count)
        return 0;
    for (uint32_t i = 0; i < a->count; i++)
        if (!msg1(a->items[i], "isEqual:", (uint32_t)o->items[i]))
            return 0;
    return 1;
}
static id ax_member(ns_array_t *a, SEL s, id o) {
    for (uint32_t i = 0; i < a->count; i++)
        if (a->items[i] == o || msg1(a->items[i], "isEqual:", (uint32_t)o))
            return a->items[i];
    return NULL;
}
static void ax_setAdd(ns_array_t *a, SEL s, id o) {
    if (!ax_member(a, s, o))
        arr_add(a, o);
}
static void ax_unionSet(ns_array_t *a, SEL s, ns_array_t *o) {
    for (uint32_t i = 0; o && i < o->count; i++)
        ax_setAdd(a, s, o->items[i]);
}
static id ax_reverseEnumerator(ns_array_t *a, SEL s) {
    ns_array_t *r = arr_new(CLS("NSArray"));
    for (uint32_t i = a->count; i > 0; i--)
        arr_add(r, a->items[i - 1]);
    return a_objectEnumerator(r, s);
}
static id ax_copy(ns_array_t *a, SEL s) { return a_arrayWithArray(object_getClass((id)a), s, a); }
static id ax_mutableCopy(ns_array_t *a, SEL s) { return a_arrayWithArray(CLS("NSMutableArray"), s, a); }
static int ax_writeToFile(ns_array_t *a, SEL s, id path, int atomic) {
    l_warn("NSArray writeToFile:%s not supported", ns_cstr(path));
    return 0;
}
static id ax_arrayWithContentsOfFile(objc_class *c, SEL s, id path) {
    id r = ns_plist_from_file(ns_cstr(path));
    return r && object_isKindOf(r, CLS("NSArray")) ? r : NULL;
}
static id ax_initWithContentsOfFile(id self, SEL s, id path) { return ax_arrayWithContentsOfFile(NULL, s, path); }
static id ax_initWithArray(ns_array_t *a, SEL s, ns_array_t *o) {
    ax_addObjectsFromArray(a, s, o);
    return a;
}
static id ax_initWithObjects(ns_array_t *a, SEL s, id first, ...) {
    va_list ap;
    va_start(ap, first);
    for (id o = first; o; o = va_arg(ap, id))
        arr_add(a, o);
    va_end(ap);
    return a;
}
static id ax_arrayWithObjectsCount(objc_class *c, SEL s, id *objs, uint32_t n) {
    ns_array_t *r = arr_new(c);
    for (uint32_t i = 0; i < n; i++)
        arr_add(r, objs[i]);
    return r;
}
static id ax_description(ns_array_t *a, SEL s) {
    char b[64];
    snprintf(b, sizeof(b), "(array of %u)", (unsigned)a->count);
    return ns_str(b);
}

static const host_method nsarray_ext_i[] = {
    {"componentsJoinedByString:", ax_componentsJoined}, {"firstObject", ax_firstObject},
    {"addObjectsFromArray:", ax_addObjectsFromArray}, {"arrayByAddingObject:", ax_arrayByAddingObject},
    {"arrayByAddingObjectsFromArray:", ax_arrayByAddingObjectsFromArray},
    {"replaceObjectAtIndex:withObject:", ax_replace}, {"exchangeObjectAtIndex:withObjectAtIndex:", ax_exchange},
    {"removeLastObject", ax_removeLast}, {"setArray:", ax_setArray}, {"subarrayWithRange:", ax_subarray},
    {"makeObjectsPerformSelector:", ax_makePerform}, {"makeObjectsPerformSelector:withObject:", ax_makePerform1},
    {"sortedArrayUsingSelector:", ax_sortedUsingSelector}, {"sortUsingSelector:", ax_sortUsingSelector},
    {"sortedArrayUsingFunction:context:", ax_sortedUsingFunction}, {"sortUsingFunction:context:", ax_sortUsingFunction},
    {"indexOfObjectIdenticalTo:", ax_indexOfIdentical}, {"isEqualToArray:", ax_isEqualToArray},
    {"member:", ax_member}, {"unionSet:", ax_unionSet}, {"reverseObjectEnumerator", ax_reverseEnumerator},
    {"copy", ax_copy}, {"mutableCopy", ax_mutableCopy}, {"writeToFile:atomically:", ax_writeToFile},
    {"initWithContentsOfFile:", ax_initWithContentsOfFile}, {"initWithArray:", ax_initWithArray},
    {"initWithObjects:", ax_initWithObjects}, {"description", ax_description}, {NULL, NULL}};
static const host_method nsarray_ext_c[] = {
    {"arrayWithContentsOfFile:", ax_arrayWithContentsOfFile}, {"arrayWithObjects:count:", ax_arrayWithObjectsCount},
    {"setWithObjects:", a_arrayWithObjects}, {"setWithArray:", a_arrayWithArray}, {"set", a_array},
    {"setWithCapacity:", a_arrayWithCapacity}, {NULL, NULL}};
// NSSet / NSMutableSet keep unique members
static const host_method nsset_ext_i[] = {{"addObject:", ax_setAdd}, {NULL, NULL}};

// ---------------------------------------------------------------- NSDictionary (more)

static id dx_valueForKey(ns_dict_t *d, SEL s, id key) { return d_objectForKey(d, s, key); }
static void dx_setValueForKey(ns_dict_t *d, SEL s, id val, id key) {
    if (val)
        dict_set(d, key, val);
    else
        d_removeObjectForKey(d, s, key);
}
static void dx_addEntries(ns_dict_t *d, SEL s, ns_dict_t *o) {
    for (uint32_t i = 0; o && i < o->count; i++)
        dict_set(d, o->keys[i], o->vals[i]);
}
static id dx_initWithDictionary(ns_dict_t *d, SEL s, ns_dict_t *o) {
    dx_addEntries(d, s, o);
    return d;
}
static id dx_dictionaryWithDictionary(objc_class *c, SEL s, ns_dict_t *o) {
    return dx_initWithDictionary((ns_dict_t *)class_createInstance(c), s, o);
}
static id dx_dictionaryWithObjectsForKeys(objc_class *c, SEL s, ns_array_t *v, ns_array_t *k) {
    ns_dict_t *d = (ns_dict_t *)class_createInstance(c);
    for (uint32_t i = 0; v && k && i < v->count && i < k->count; i++)
        dict_set(d, k->items[i], v->items[i]);
    return d;
}
static id dx_initWithObjectsForKeys(ns_dict_t *d, SEL s, ns_array_t *v, ns_array_t *k) {
    for (uint32_t i = 0; v && k && i < v->count && i < k->count; i++)
        dict_set(d, k->items[i], v->items[i]);
    return d;
}
static id dx_initWithObjectsAndKeys(ns_dict_t *d, SEL s, id first, ...) {
    va_list ap;
    va_start(ap, first);
    for (id v = first; v; v = va_arg(ap, id)) {
        id k = va_arg(ap, id);
        dict_set(d, k, v);
    }
    va_end(ap);
    return d;
}
static id dx_dictionaryWithObjectsKeysCount(objc_class *c, SEL s, id *v, id *k, uint32_t n) {
    ns_dict_t *d = (ns_dict_t *)class_createInstance(c);
    for (uint32_t i = 0; i < n; i++)
        dict_set(d, k[i], v[i]);
    return d;
}
static void dx_removeAll(ns_dict_t *d, SEL s) { d->count = 0; }
static void dx_removeObjectsForKeys(ns_dict_t *d, SEL s, ns_array_t *k) {
    for (uint32_t i = 0; k && i < k->count; i++)
        d_removeObjectForKey(d, s, k->items[i]);
}
static id dx_keyEnumerator(ns_dict_t *d, SEL s) { return a_objectEnumerator((ns_array_t *)d_allKeys(d, s), s); }
static id dx_objectEnumerator(ns_dict_t *d, SEL s) { return a_objectEnumerator((ns_array_t *)d_allValues(d, s), s); }
static id dx_allKeysForObject(ns_dict_t *d, SEL s, id o) {
    id a = ns_array();
    for (uint32_t i = 0; i < d->count; i++)
        if (d->vals[i] == o || msg1(d->vals[i], "isEqual:", (uint32_t)o))
            ns_array_add(a, d->keys[i]);
    return a;
}
static id dx_copy(ns_dict_t *d, SEL s) { return dx_dictionaryWithDictionary(object_getClass((id)d), s, d); }
static id dx_mutableCopy(ns_dict_t *d, SEL s) { return dx_dictionaryWithDictionary(CLS("NSMutableDictionary"), s, d); }
static id dx_dictionaryWithContentsOfFile(objc_class *c, SEL s, id path) {
    id r = ns_plist_from_file(ns_cstr(path));
    return r && object_isKindOf(r, CLS("NSDictionary")) ? r : NULL;
}
static id dx_initWithContentsOfFile(id self, SEL s, id path) { return dx_dictionaryWithContentsOfFile(NULL, s, path); }
static int dx_writeToFile(ns_dict_t *d, SEL s, id path, int atomic) {
    l_warn("NSDictionary writeToFile:%s not supported", ns_cstr(path));
    return 0;
}
static id dx_description(ns_dict_t *d, SEL s) {
    char b[64];
    snprintf(b, sizeof(b), "{dictionary of %u}", (unsigned)d->count);
    return ns_str(b);
}
static const host_method nsdict_ext_i[] = {
    {"valueForKey:", dx_valueForKey}, {"setValue:forKey:", dx_setValueForKey},
    {"addEntriesFromDictionary:", dx_addEntries}, {"initWithDictionary:", dx_initWithDictionary},
    {"initWithObjects:forKeys:", dx_initWithObjectsForKeys}, {"initWithObjectsAndKeys:", dx_initWithObjectsAndKeys},
    {"removeAllObjects", dx_removeAll}, {"removeObjectsForKeys:", dx_removeObjectsForKeys},
    {"keyEnumerator", dx_keyEnumerator}, {"objectEnumerator", dx_objectEnumerator},
    {"allKeysForObject:", dx_allKeysForObject}, {"copy", dx_copy}, {"mutableCopy", dx_mutableCopy},
    {"initWithContentsOfFile:", dx_initWithContentsOfFile}, {"writeToFile:atomically:", dx_writeToFile},
    {"description", dx_description}, {NULL, NULL}};
static const host_method nsdict_ext_c[] = {
    {"dictionaryWithDictionary:", dx_dictionaryWithDictionary},
    {"dictionaryWithObjects:forKeys:", dx_dictionaryWithObjectsForKeys},
    {"dictionaryWithObjects:forKeys:count:", dx_dictionaryWithObjectsKeysCount},
    {"dictionaryWithContentsOfFile:", dx_dictionaryWithContentsOfFile}, {NULL, NULL}};

// ---------------------------------------------------------------- NSNumber (more)

static id nx_numberWithLongLong(id c, SEL s, uint32_t lo, uint32_t hi) {
    ns_number_t *n = num_new();
    n->i = (long long)((uint64_t)hi << 32 | lo);
    n->d = (double)n->i;
    return n;
}
static id nx_numberWithChar(id c, SEL s, int v) { return n_numberWithInt(c, s, (signed char)v); }
static id nx_numberWithShort(id c, SEL s, int v) { return n_numberWithInt(c, s, (short)v); }
static id nx_numberWithUnsignedChar(id c, SEL s, int v) { return n_numberWithInt(c, s, (unsigned char)v); }
static id nx_numberWithUnsignedShort(id c, SEL s, int v) { return n_numberWithInt(c, s, (unsigned short)v); }
static id nx_initWithInt(ns_number_t *n, SEL s, int v) {
    n->i = v, n->d = v;
    return n;
}
static id nx_initWithBool(ns_number_t *n, SEL s, int v) { return nx_initWithInt(n, s, !!v); }
SOFTFP static id nx_initWithFloat(ns_number_t *n, SEL s, float v) {
    n->is_float = 1, n->d = v, n->i = (long long)v;
    return n;
}
SOFTFP static id nx_initWithDouble(ns_number_t *n, SEL s, double v) {
    n->is_float = 1, n->d = v, n->i = (long long)v;
    return n;
}
static long long nx_longLongValue(ns_number_t *n, SEL s) { return n->i; }
static int nx_charValue(ns_number_t *n, SEL s) { return (signed char)n->i; }
static int nx_shortValue(ns_number_t *n, SEL s) { return (short)n->i; }
static int nx_compare(ns_number_t *n, SEL s, ns_number_t *o) {
    double a = n->is_float ? n->d : (double)n->i, b = !o ? 0 : o->is_float ? o->d : (double)o->i;
    return a < b ? -1 : a > b ? 1 : 0;
}
static const char *nx_objCType(ns_number_t *n, SEL s) { return n->is_float ? "d" : "i"; }
static const host_method nsnumber_ext_i[] = {
    {"initWithInt:", nx_initWithInt}, {"initWithInteger:", nx_initWithInt}, {"initWithUnsignedInt:", nx_initWithInt},
    {"initWithBool:", nx_initWithBool}, {"initWithFloat:", nx_initWithFloat}, {"initWithDouble:", nx_initWithDouble},
    {"longLongValue", nx_longLongValue}, {"unsignedLongLongValue", nx_longLongValue}, {"longValue", n_intValue},
    {"unsignedLongValue", n_intValue}, {"unsignedIntegerValue", n_intValue}, {"charValue", nx_charValue},
    {"unsignedCharValue", nx_charValue}, {"shortValue", nx_shortValue}, {"unsignedShortValue", nx_shortValue},
    {"compare:", nx_compare}, {"objCType", nx_objCType}, {"copy", o_self}, {NULL, NULL}};
static const host_method nsnumber_ext_c[] = {
    {"numberWithLongLong:", nx_numberWithLongLong}, {"numberWithUnsignedLongLong:", nx_numberWithLongLong},
    {"numberWithLong:", n_numberWithInt}, {"numberWithUnsignedLong:", n_numberWithInt},
    {"numberWithChar:", nx_numberWithChar}, {"numberWithShort:", nx_numberWithShort},
    {"numberWithUnsignedChar:", nx_numberWithUnsignedChar}, {"numberWithUnsignedShort:", nx_numberWithUnsignedShort},
    {"numberWithUnsignedInteger:", n_numberWithInt}, {NULL, NULL}};

// ---------------------------------------------------------------- NSBundle (more)

static id the_info_dict;
static id bx_infoDictionary(id self, SEL s) {
    if (!the_info_dict) {
        the_info_dict = ns_plist_from_file(BUNDLE_PATH "Info.plist");
        if (!the_info_dict)
            the_info_dict = class_createInstance(CLS("NSMutableDictionary"));
    }
    return the_info_dict;
}
static id bx_objectForInfoDictionaryKey(id self, SEL s, id key) {
    id v = d_objectForKey((ns_dict_t *)bx_infoDictionary(self, s), s, key);
    return v ? v : b_objectForInfoDictionaryKey(self, s, key);
}
static id bx_pathForResourceInDir(id self, SEL s, id name, id type, id dir) {
    if (!dir || !*ns_cstr(dir))
        return b_pathForResource(self, s, name, type);
    char n[512];
    snprintf(n, sizeof(n), "%s/%s", ns_cstr(dir), ns_cstr(name));
    return b_pathForResource(self, s, ns_str(n), type);
}
static id bx_pathsForResources(id self, SEL s, id type, id dir) {
    id a = ns_array();
    char p[512];
    snprintf(p, sizeof(p), BUNDLE_PATH "%s", dir ? ns_cstr(dir) : "");
    SceUID d = sceIoDopen(p);
    if (d < 0)
        return a;
    SceIoDirent e;
    const char *t = ns_cstr(type);
    while (sceIoDread(d, &e) > 0) {
        const char *dot = strrchr(e.d_name, '.');
        if (!*t || (dot && !strcmp(dot + 1, t))) {
            char f[768];
            snprintf(f, sizeof(f), "%s%s%s", p, p[strlen(p) - 1] == '/' ? "" : "/", e.d_name);
            ns_array_add(a, ns_str(f));
        }
    }
    sceIoDclose(d);
    return a;
}
static id bx_bundleIdentifier(id self, SEL s) { return ns_str(GAME_BUNDLE_ID); }
static id bx_executablePath(id self, SEL s) { return ns_str(BUNDLE_PATH GAME_EXECUTABLE); }
static id bx_preferredLocalizations(id self, SEL s) {
    id a = ns_array();
    ns_array_add(a, ns_str("en"));
    return a;
}
static id bx_bundleURL(id self, SEL s) { return url_new(b_resourcePath(self, s)); }
static id bx_URLForResource(id self, SEL s, id name, id ext) {
    id p = b_pathForResource(self, s, name, ext);
    return p ? url_new(p) : NULL;
}
static id bx_loadNib(id self, SEL s, id name, id owner, id opts) {
    l_warn("NSBundle loadNibNamed:%s ignored", ns_cstr(name));
    return ns_array();
}
static const host_method nsbundle_ext_i[] = {
    {"infoDictionary", bx_infoDictionary}, {"localizedInfoDictionary", bx_infoDictionary},
    {"objectForInfoDictionaryKey:", bx_objectForInfoDictionaryKey},
    {"pathForResource:ofType:inDirectory:", bx_pathForResourceInDir},
    {"pathsForResourcesOfType:inDirectory:", bx_pathsForResources}, {"bundleIdentifier", bx_bundleIdentifier},
    {"executablePath", bx_executablePath}, {"preferredLocalizations", bx_preferredLocalizations},
    {"localizations", bx_preferredLocalizations}, {"bundleURL", bx_bundleURL}, {"resourceURL", bx_bundleURL},
    {"URLForResource:withExtension:", bx_URLForResource}, {"loadNibNamed:owner:options:", bx_loadNib}, {NULL, NULL}};

// ---------------------------------------------------------------- NSURL (more)

static id ux_lastPathComponent(ns_url_t *u, SEL s) { return s_lastPathComponent(u->path, s); }
static id ux_pathExtension(ns_url_t *u, SEL s) { return s_pathExtension(u->path, s); }
static id ux_appendingPathComponent(ns_url_t *u, SEL s, id c) { return url_new(s_stringByAppendingPathComponent(u->path, s, c)); }
static id ux_deletingLastPathComponent(ns_url_t *u, SEL s) { return url_new(sx_deletingLastPathComponent(u->path, s)); }
static int ux_isFileURL(ns_url_t *u, SEL s) { return strstr(ns_cstr(u->path), "://") == NULL; }
static id ux_initFileURLWithPath(ns_url_t *u, SEL s, id p) {
    u->path = p;
    return u;
}
static id ux_host(ns_url_t *u, SEL s) {
    const char *p = strstr(ns_cstr(u->path), "://");
    if (!p)
        return NULL;
    p += 3;
    const char *e = p + strcspn(p, "/:?");
    return ns_strn(p, e - p);
}
static id ux_scheme(ns_url_t *u, SEL s) {
    const char *a = ns_cstr(u->path), *p = strstr(a, "://");
    return p ? ns_strn(a, p - a) : ns_str("file");
}
static const host_method nsurl_ext_i[] = {
    {"lastPathComponent", ux_lastPathComponent}, {"pathExtension", ux_pathExtension},
    {"URLByAppendingPathComponent:", ux_appendingPathComponent},
    {"URLByDeletingLastPathComponent", ux_deletingLastPathComponent}, {"isFileURL", ux_isFileURL},
    {"initFileURLWithPath:", ux_initFileURLWithPath}, {"initWithString:", ux_initFileURLWithPath},
    {"host", ux_host}, {"scheme", ux_scheme}, {NULL, NULL}};

// ---------------------------------------------------------------- NSFileManager

static void mkdirs(const char *path) {
    char p[512];
    snprintf(p, sizeof(p), "%s", path);
    for (char *q = strchr(p, '/'); q; q = strchr(q + 1, '/')) {
        *q = 0;
        if (strchr(p, ':') && p[strlen(p) - 1] != ':')
            sceIoMkdir(p, 0777), file_cache_invalidate();
        *q = '/';
    }
    sceIoMkdir(p, 0777);
    file_cache_invalidate();
}
static int is_dir(const char *p) {
    SceIoStat st;
    return sceIoGetstat(p, &st) >= 0 && SCE_S_ISDIR(st.st_mode);
}
static id fm_default(id c, SEL s) { return dummy_singleton("NSFileManager"); }
static int fm_fileExists(id self, SEL s, id path) {
    const char *c = ns_cstr(path);
    int r = file_exists(c);
    if (!r && c) {
        static int n;
        if (n++ < 40)
            l_debug("NSFileManager: %s does not exist", c);
    }
    return r;
}
static int fm_fileExistsIsDir(id self, SEL s, id path, int8_t *isdir) {
    SceIoStat st;
    int ok = sceIoGetstat(ns_cstr(path), &st) >= 0;
    if (isdir)
        *isdir = ok && SCE_S_ISDIR(st.st_mode);
    return ok;
}
static int fm_createDir(id self, SEL s, id path, int inter, id attrs, id *err) {
    if (err)
        *err = NULL;
    if (inter)
        mkdirs(ns_cstr(path));
    else
        sceIoMkdir(ns_cstr(path), 0777), file_cache_invalidate();
    return is_dir(ns_cstr(path));
}
static int fm_createDir2(id self, SEL s, id path, id attrs) { return fm_createDir(self, s, path, 1, attrs, NULL); }
static int rm_rf(const char *p) {
    if (!is_dir(p))
        file_cache_invalidate();
        return sceIoRemove(p) >= 0;
    SceUID d = sceIoDopen(p);
    if (d >= 0) {
        SceIoDirent e;
        while (sceIoDread(d, &e) > 0) {
            if (!strcmp(e.d_name, ".") || !strcmp(e.d_name, ".."))
                continue;
            char c[768];
            snprintf(c, sizeof(c), "%s/%s", p, e.d_name);
            rm_rf(c);
        }
        sceIoDclose(d);
    }
    file_cache_invalidate();
    return sceIoRmdir(p) >= 0;
}
static int fm_remove(id self, SEL s, id path, id *err) {
    if (err)
        *err = NULL;
    return rm_rf(ns_cstr(path));
}
static int fm_remove2(id self, SEL s, id path, id handler) { return rm_rf(ns_cstr(path)); }
static id fm_contents(id self, SEL s, id path, id *err) {
    if (err)
        *err = NULL;
    SceUID d = sceIoDopen(ns_cstr(path));
    if (d < 0)
        return NULL;
    id a = ns_array();
    SceIoDirent e;
    while (sceIoDread(d, &e) > 0)
        if (strcmp(e.d_name, ".") && strcmp(e.d_name, ".."))
            ns_array_add(a, ns_str(e.d_name));
    sceIoDclose(d);
    return a;
}
static id fm_contents1(id self, SEL s, id path) { return fm_contents(self, s, path, NULL); }
static id k_NSFileSize, k_NSFileModificationDate, k_NSFileType, k_NSFileTypeDirectory, k_NSFileTypeRegular,
    k_NSFileSystemSize, k_NSFileSystemFreeSize;
static id fm_attributes(id self, SEL s, id path, id *err) {
    if (err)
        *err = NULL;
    SceIoStat st;
    if (sceIoGetstat(ns_cstr(path), &st) < 0)
        return NULL;
    ns_dict_t *d = (ns_dict_t *)class_createInstance(CLS("NSMutableDictionary"));
    ns_number_t *n = num_new();
    n->i = st.st_size, n->d = (double)st.st_size;
    dict_set(d, k_NSFileSize, n);
    dict_set(d, k_NSFileType, SCE_S_ISDIR(st.st_mode) ? k_NSFileTypeDirectory : k_NSFileTypeRegular);
    dict_set(d, k_NSFileModificationDate, date_new(now_ref()));
    return d;
}
static id fm_attributes2(id self, SEL s, id path, int traverse) { return fm_attributes(self, s, path, NULL); }
static id fm_fsAttributes(id self, SEL s, id path, id *err) {
    if (err)
        *err = NULL;
    ns_dict_t *d = (ns_dict_t *)class_createInstance(CLS("NSMutableDictionary"));
    ns_number_t *a = num_new(), *f = num_new();
    a->i = 4LL << 30, a->d = (double)a->i;
    f->i = 1LL << 30, f->d = (double)f->i;
    dict_set(d, k_NSFileSystemSize, a);
    dict_set(d, k_NSFileSystemFreeSize, f);
    return d;
}
static int copy_file(const char *a, const char *b) {
    uint32_t n;
    char *buf = read_file(a, &n);
    if (!buf)
        return 0;
    int ok = write_file(b, buf, n);
    free(buf);
    return ok;
}
static int fm_copy(id self, SEL s, id a, id b, id *err) {
    if (err)
        *err = NULL;
    return copy_file(ns_cstr(a), ns_cstr(b));
}
static int fm_move(id self, SEL s, id a, id b, id *err) {
    if (err)
        *err = NULL;
    file_cache_invalidate();
    return sceIoRename(ns_cstr(a), ns_cstr(b)) >= 0;
}
static int fm_createFile(id self, SEL s, id path, ns_data_t *data, id attrs) {
    return write_file(ns_cstr(path), data ? data->bytes : (uint8_t *)"", data ? data->len : 0);
}
static id fm_contentsAtPath(id self, SEL s, id path) { return da_dataWithContentsOfFile(CLS("NSData"), s, path); }
static id fm_currentDirectoryPath(id self, SEL s) { return b_resourcePath(self, s); }
static const host_method nsfilemanager_i[] = {
    {"fileExistsAtPath:", fm_fileExists}, {"fileExistsAtPath:isDirectory:", fm_fileExistsIsDir},
    {"isReadableFileAtPath:", fm_fileExists}, {"isWritableFileAtPath:", o_one}, {"isDeletableFileAtPath:", o_one},
    {"createDirectoryAtPath:withIntermediateDirectories:attributes:error:", fm_createDir},
    {"createDirectoryAtPath:attributes:", fm_createDir2}, {"removeItemAtPath:error:", fm_remove},
    {"removeFileAtPath:handler:", fm_remove2}, {"contentsOfDirectoryAtPath:error:", fm_contents},
    {"directoryContentsAtPath:", fm_contents1}, {"attributesOfItemAtPath:error:", fm_attributes},
    {"fileAttributesAtPath:traverseLink:", fm_attributes2},
    {"attributesOfFileSystemForPath:error:", fm_fsAttributes}, {"copyItemAtPath:toPath:error:", fm_copy},
    {"moveItemAtPath:toPath:error:", fm_move}, {"createFileAtPath:contents:attributes:", fm_createFile},
    {"contentsAtPath:", fm_contentsAtPath}, {"currentDirectoryPath", fm_currentDirectoryPath}, {NULL, NULL}};
static const host_method nsfilemanager_c[] = {{"defaultManager", fm_default}, {NULL, NULL}};

// ---------------------------------------------------------------- NSUserDefaults (saves/userdefaults.txt)

static ns_dict_t *ud_dict;
static void ud_load(void);
static id ud_standard(id c, SEL s) {
    ud_load();
    return dummy_singleton("NSUserDefaults");
}
static id ud_objectForKey(id self, SEL s, id key) { return d_objectForKey(ud_dict, s, key); }
static void ud_save(void);
static void ud_setObject(id self, SEL s, id val, id key) {
    if (val)
        dict_set(ud_dict, key, val);
    else
        d_removeObjectForKey(ud_dict, s, key);
}
static void ud_remove(id self, SEL s, id key) { d_removeObjectForKey(ud_dict, s, key); }
static int ud_integerForKey(id self, SEL s, id key) {
    id v = ud_objectForKey(self, s, key);
    return v ? (int)msg(v, "intValue") : 0;
}
static int ud_boolForKey(id self, SEL s, id key) {
    id v = ud_objectForKey(self, s, key);
    return v ? (int)(msg(v, "boolValue") & 0xFF) : 0;
}
SOFTFP static float ud_floatForKey(id self, SEL s, id key) {
    id v = ud_objectForKey(self, s, key);
    if (!v)
        return 0;
    if (object_isKindOf(v, CLS("NSNumber")))
        return (float)((ns_number_t *)v)->d;
    return (float)atof(ns_cstr(v));
}
SOFTFP static double ud_doubleForKey(id self, SEL s, id key) {
    id v = ud_objectForKey(self, s, key);
    if (!v)
        return 0;
    if (object_isKindOf(v, CLS("NSNumber")))
        return ((ns_number_t *)v)->d;
    return atof(ns_cstr(v));
}
static void ud_setInteger(id self, SEL s, int v, id key) { ud_setObject(self, s, n_numberWithInt(NULL, s, v), key); }
static void ud_setBool(id self, SEL s, int v, id key) { ud_setObject(self, s, n_numberWithBool(NULL, s, v & 0xFF), key); }
SOFTFP static void ud_setFloat(id self, SEL s, float v, id key) { ud_setObject(self, s, n_numberWithDouble(NULL, s, v), key); }
SOFTFP static void ud_setDouble(id self, SEL s, double v, id key) { ud_setObject(self, s, n_numberWithDouble(NULL, s, v), key); }
static id ud_stringForKey(id self, SEL s, id key) {
    id v = ud_objectForKey(self, s, key);
    return v && is_string(v) ? v : v && object_isKindOf(v, CLS("NSNumber")) ? n_stringValue(v, s) : NULL;
}
static id ud_typed(id self, SEL s, id key, const char *cls) {
    id v = ud_objectForKey(self, s, key);
    return v && object_isKindOf(v, CLS(cls)) ? v : NULL;
}
static id ud_arrayForKey(id self, SEL s, id key) { return ud_typed(self, s, key, "NSArray"); }
static id ud_dictionaryForKey(id self, SEL s, id key) { return ud_typed(self, s, key, "NSDictionary"); }
static id ud_dataForKey(id self, SEL s, id key) { return ud_typed(self, s, key, "NSData"); }
static void ud_registerDefaults(id self, SEL s, ns_dict_t *d) {
    for (uint32_t i = 0; d && i < d->count; i++)
        if (!d_objectForKey(ud_dict, s, d->keys[i]))
            dict_set(ud_dict, d->keys[i], d->vals[i]);
}
static int ud_synchronize(id self, SEL s) {
    ud_save();
    return 1;
}
static id ud_dictionaryRepresentation(id self, SEL s) { return ud_dict; }

// Simple text format: one entry per line, "<type> <key>\t<value>" with i (integer), f (float), s (string),
// x (data, hex). Arrays and dictionaries are kept in memory only.
#define UD_PATH DOCS_PATH "userdefaults.txt"
static void ud_load(void) {
    if (ud_dict)
        return;
    ud_dict = (ns_dict_t *)class_createInstance(CLS("NSMutableDictionary"));
    uint32_t n;
    char *b = read_file(UD_PATH, &n);
    if (!b)
        return;
    char *save, *line;
    for (line = strtok_r(b, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *tab = strchr(line, '\t');
        if (!tab || strlen(line) < 3 || line[1] != ' ')
            continue;
        *tab = 0;
        id key = ns_str(line + 2), val = NULL;
        const char *v = tab + 1;
        switch (line[0]) {
        case 'i': {
            ns_number_t *num = num_new();
            num->i = atoll(v), num->d = (double)num->i;
            val = num;
            break;
        }
        case 'f': val = n_numberWithDouble(NULL, NULL, atof(v)); break;
        case 's': {
            char *u = strdup(v), *q = u;
            for (const char *p = v; *p; p++) // unescape \n and backslash
                *q++ = p[0] == '\\' && p[1] ? (++p, *p == 'n' ? '\n' : *p) : *p;
            *q = 0;
            val = ns_str(u);
            free(u);
            break;
        }
        case 'x': {
            size_t l = strlen(v) / 2;
            ns_data_t *d = data_new(CLS("NSMutableData"), NULL, 0);
            for (size_t i = 0; i < l; i++) {
                unsigned int c;
                sscanf(v + 2 * i, "%2x", &c);
                uint8_t ch = c;
                data_append(d, &ch, 1);
            }
            val = d;
            break;
        }
        }
        if (val)
            dict_set(ud_dict, key, val);
    }
    free(b);
}
static void ud_save(void) {
    if (!ud_dict)
        return;
    mkdirs(DOCS_PATH "x");
    sceIoRmdir(DOCS_PATH "x");
    file_cache_invalidate();
    FILE *f = fopen(UD_PATH, "w");
    if (!f)
        return;
    for (uint32_t i = 0; i < ud_dict->count; i++) {
        id k = ud_dict->keys[i], v = ud_dict->vals[i];
        if (!is_string(k) || !v)
            continue;
        if (object_isKindOf(v, CLS("NSNumber"))) {
            ns_number_t *n = v;
            if (n->is_float)
                fprintf(f, "f %s\t%.17g\n", ns_cstr(k), n->d);
            else
                fprintf(f, "i %s\t%lld\n", ns_cstr(k), n->i);
        } else if (is_string(v)) {
            fprintf(f, "s %s\t", ns_cstr(k));
            for (const char *p = ns_cstr(v); *p; p++)
                if (*p == '\n')
                    fputs("\\n", f);
                else if (*p == '\\')
                    fputs("\\\\", f);
                else
                    fputc(*p, f);
            fputc('\n', f);
        } else if (object_isKindOf(v, CLS("NSData"))) {
            ns_data_t *d = v;
            fprintf(f, "x %s\t", ns_cstr(k));
            for (uint32_t j = 0; j < d->len; j++)
                fprintf(f, "%02x", d->bytes[j]);
            fputc('\n', f);
        }
    }
    fclose(f);
}
static const host_method nsuserdefaults_i[] = {
    {"objectForKey:", ud_objectForKey}, {"setObject:forKey:", ud_setObject}, {"removeObjectForKey:", ud_remove},
    {"integerForKey:", ud_integerForKey}, {"boolForKey:", ud_boolForKey}, {"floatForKey:", ud_floatForKey},
    {"doubleForKey:", ud_doubleForKey}, {"setInteger:forKey:", ud_setInteger}, {"setBool:forKey:", ud_setBool},
    {"setFloat:forKey:", ud_setFloat}, {"setDouble:forKey:", ud_setDouble}, {"stringForKey:", ud_stringForKey},
    {"arrayForKey:", ud_arrayForKey}, {"dictionaryForKey:", ud_dictionaryForKey}, {"dataForKey:", ud_dataForKey},
    {"stringArrayForKey:", ud_arrayForKey}, {"registerDefaults:", ud_registerDefaults},
    {"synchronize", ud_synchronize}, {"dictionaryRepresentation", ud_dictionaryRepresentation},
    {"setValue:forKey:", ud_setObject}, {"valueForKey:", ud_objectForKey}, {NULL, NULL}};
static const host_method nsuserdefaults_c[] = {{"standardUserDefaults", ud_standard}, {NULL, NULL}};

// ---------------------------------------------------------------- NSLock / NSRecursiveLock / NSCondition

typedef struct {
    objc_class *isa;
    pthread_mutex_t *m;
    pthread_cond_t *c;
    int condition; // NSConditionLock
} ns_lock_t;
static void lock_ensure(ns_lock_t *l) {
    if (l->m)
        return;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_t *m = malloc(sizeof(*m));
    pthread_mutex_init(m, &a);
    pthread_cond_t *c = malloc(sizeof(*c));
    pthread_cond_init(c, NULL);
    l->c = c;
    l->m = m;
}
static id lk_init(ns_lock_t *l, SEL s) {
    lock_ensure(l);
    return l;
}
static id lk_initWithCondition(ns_lock_t *l, SEL s, int c) {
    lock_ensure(l);
    l->condition = c;
    return l;
}
static void lk_lock(ns_lock_t *l, SEL s) {
    lock_ensure(l);
    pthread_mutex_lock(l->m);
}
static void lk_unlock(ns_lock_t *l, SEL s) {
    lock_ensure(l);
    pthread_mutex_unlock(l->m);
}
static int lk_tryLock(ns_lock_t *l, SEL s) {
    lock_ensure(l);
    return pthread_mutex_trylock(l->m) == 0;
}
static void lk_wait(ns_lock_t *l, SEL s) {
    lock_ensure(l);
    pthread_cond_wait(l->c, l->m);
}
static int lk_waitUntilDate(ns_lock_t *l, SEL s, ns_date_t *d) {
    lock_ensure(l);
    double t = d ? d->t + UNIX_TO_REF : 0;
    struct timespec ts = {(time_t)t, (long)((t - (time_t)t) * 1e9)};
    return pthread_cond_timedwait(l->c, l->m, &ts) == 0;
}
static void lk_signal(ns_lock_t *l, SEL s) {
    lock_ensure(l);
    pthread_cond_signal(l->c);
}
static void lk_broadcast(ns_lock_t *l, SEL s) {
    lock_ensure(l);
    pthread_cond_broadcast(l->c);
}
static int lk_condition(ns_lock_t *l, SEL s) { return l->condition; }
static void lk_lockWhenCondition(ns_lock_t *l, SEL s, int c) {
    lk_lock(l, s);
    while (l->condition != c)
        pthread_cond_wait(l->c, l->m);
}
static void lk_unlockWithCondition(ns_lock_t *l, SEL s, int c) {
    l->condition = c;
    pthread_cond_broadcast(l->c);
    lk_unlock(l, s);
}
static const host_method nslock_i[] = {
    {"init", lk_init}, {"initWithCondition:", lk_initWithCondition}, {"lock", lk_lock}, {"unlock", lk_unlock},
    {"tryLock", lk_tryLock}, {"wait", lk_wait}, {"waitUntilDate:", lk_waitUntilDate}, {"signal", lk_signal},
    {"broadcast", lk_broadcast}, {"condition", lk_condition}, {"lockWhenCondition:", lk_lockWhenCondition},
    {"unlockWithCondition:", lk_unlockWithCondition}, {"setName:", o_void}, {NULL, NULL}};

// @synchronized
static pthread_mutex_t sync_lock;
static void sync_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&sync_lock, &a);
}
static int f_objc_sync_enter(id o) {
    pthread_mutex_lock(&sync_lock);
    return 0;
}
static int f_objc_sync_exit(id o) {
    pthread_mutex_unlock(&sync_lock);
    return 0;
}

// ---------------------------------------------------------------- small classes

static id null_get(id c, SEL s) { return dummy_singleton("NSNull"); }
static const host_method nsnull_c[] = {{"null", null_get}, {NULL, NULL}};

static id pi_get(id c, SEL s) { return dummy_singleton("NSProcessInfo"); }
static int pi_processorCount(id self, SEL s) { return 1; }
SOFTFP static double pi_systemUptime(id self, SEL s) { return sceKernelGetProcessTimeWide() / 1e6; }
static id pi_osVersion(id self, SEL s) { return ns_str("Version 4.3 (Build 8F190)"); }
static id pi_environment(id self, SEL s) { return class_createInstance(CLS("NSMutableDictionary")); }
static id pi_arguments(id self, SEL s) { return ns_array(); }
static id pi_processName(id self, SEL s) { return ns_str(GAME_EXECUTABLE); }
static id pi_guid(id self, SEL s) {
    char b[48];
    snprintf(b, sizeof(b), "%08X-%04X-4%03X-A%03X-%08X%04X", rand(), rand() & 0xFFFF, rand() & 0xFFF, rand() & 0xFFF,
             rand(), rand() & 0xFFFF);
    return ns_str(b);
}
static int pi_pid(id self, SEL s) { return 1; }
static uint64_t pi_physicalMemory(id self, SEL s) { return 512ull << 20; }
static const host_method nsprocessinfo_i[] = {
    {"processorCount", pi_processorCount}, {"activeProcessorCount", pi_processorCount},
    {"systemUptime", pi_systemUptime}, {"operatingSystemVersionString", pi_osVersion},
    {"environment", pi_environment}, {"arguments", pi_arguments}, {"processName", pi_processName},
    {"globallyUniqueString", pi_guid}, {"processIdentifier", pi_pid}, {"physicalMemory", pi_physicalMemory},
    {NULL, NULL}};
static const host_method nsprocessinfo_c[] = {{"processInfo", pi_get}, {NULL, NULL}};

// NSLocale: from the console language
static const char *lang_code(void) {
    const char *l = bundle_lproj();
    return !strcmp(l, "Japanese.lproj") ? "ja" : !strcmp(l, "French.lproj") ? "fr" : !strcmp(l, "Spanish.lproj") ? "es"
         : !strcmp(l, "German.lproj") ? "de" : !strcmp(l, "Italian.lproj") ? "it" : "en";
}
static id k_NSLocaleLanguageCode, k_NSLocaleCountryCode, k_NSLocaleCurrencyCode, k_NSLocaleCurrencySymbol,
    k_kCFLocaleLanguageCode;
static id loc_current(id c, SEL s) { return dummy_singleton("NSLocale"); }
static id loc_preferredLanguages(id c, SEL s) {
    id a = ns_array();
    ns_array_add(a, ns_str(lang_code()));
    return a;
}
static id loc_objectForKey(id self, SEL s, id key) {
    const char *k = ns_cstr(key);
    if (strstr(k, "LanguageCode") || !strcmp(k, "languageCode"))
        return ns_str(lang_code());
    if (strstr(k, "CountryCode") || !strcmp(k, "countryCode"))
        return ns_str("US");
    if (strstr(k, "CurrencyCode"))
        return ns_str("USD");
    if (strstr(k, "CurrencySymbol"))
        return ns_str("$");
    if (strstr(k, "DecimalSeparator"))
        return ns_str(".");
    return NULL;
}
static id loc_identifier(id self, SEL s) {
    char b[16];
    snprintf(b, sizeof(b), "%s_US", lang_code());
    return ns_str(b);
}
static id loc_initWithIdentifier(id self, SEL s, id ident) { return self; }
static const host_method nslocale_i[] = {
    {"objectForKey:", loc_objectForKey}, {"localeIdentifier", loc_identifier},
    {"initWithLocaleIdentifier:", loc_initWithIdentifier}, {"displayNameForKey:value:", loc_objectForKey},
    {NULL, NULL}};
static id loc_withIdentifier(id c, SEL s, id ident) { return loc_current(c, s); } // one locale: the console's
static id loc_canonical(id c, SEL s, id ident) { return ident ? ident : loc_identifier(loc_current(c, s), s); }
static const host_method nslocale_c[] = {
    {"currentLocale", loc_current}, {"systemLocale", loc_current}, {"autoupdatingCurrentLocale", loc_current},
    {"localeWithLocaleIdentifier:", loc_withIdentifier}, {"canonicalLocaleIdentifierFromString:", loc_canonical},
    {"canonicalLanguageIdentifierFromString:", loc_canonical},
    {"preferredLanguages", loc_preferredLanguages}, {NULL, NULL}};

static id tz_get(id c, SEL s) { return dummy_singleton("NSTimeZone"); }
static int tz_secondsFromGMT(id self, SEL s) { return 0; }
static id tz_name(id self, SEL s) { return ns_str("GMT"); }
static id tz_timeZoneWithName(id c, SEL s, id n) { return dummy_singleton("NSTimeZone"); }
static const host_method nstimezone_i[] = {
    {"secondsFromGMT", tz_secondsFromGMT}, {"secondsFromGMTForDate:", tz_secondsFromGMT}, {"name", tz_name},
    {"abbreviation", tz_name}, {"isDaylightSavingTime", o_zero}, {NULL, NULL}};
static const host_method nstimezone_c[] = {
    {"localTimeZone", tz_get}, {"systemTimeZone", tz_get}, {"defaultTimeZone", tz_get},
    {"timeZoneWithName:", tz_timeZoneWithName}, {"timeZoneWithAbbreviation:", tz_timeZoneWithName},
    {"timeZoneForSecondsFromGMT:", tz_timeZoneWithName}, {"setDefaultTimeZone:", o_void}, {NULL, NULL}};

typedef struct {
    objc_class *isa;
    uint32_t w[4];
} ns_value_t;
static id val_new(const uint32_t *w, int n) {
    ns_value_t *v = (ns_value_t *)class_createInstance(CLS("NSValue"));
    memcpy(v->w, w, n * 4);
    return v;
}
static id val_withPointer(id c, SEL s, void *p) {
    uint32_t w = (uint32_t)p;
    return val_new(&w, 1);
}
static void *val_pointer(ns_value_t *v, SEL s) { return (void *)v->w[0]; }
static id val_withCGPoint(id c, SEL s, uint32_t x, uint32_t y) {
    uint32_t w[2] = {x, y};
    return val_new(w, 2);
}
static id val_withCGRect(id c, SEL s, uint32_t x, uint32_t y, uint32_t ww, uint32_t h) {
    uint32_t w[4] = {x, y, ww, h};
    return val_new(w, 4);
}
static id val_withRange(id c, SEL s, uint32_t loc, uint32_t len) {
    uint32_t w[2] = {loc, len};
    return val_new(w, 2);
}
static uint64_t val_pair(ns_value_t *v, SEL s) { return (uint64_t)v->w[1] << 32 | v->w[0]; }
static void val_rect(CGRect *r, ns_value_t *v, SEL s) { memcpy(r, v->w, 16); }
static void val_range(ns_range *r, ns_value_t *v, SEL s) { memcpy(r, v->w, 8); }
static void val_getValue(ns_value_t *v, SEL s, void *buf) { memcpy(buf, v->w, 16); }
static int val_isEqual(ns_value_t *v, SEL s, ns_value_t *o) {
    return o && object_isKindOf((id)o, CLS("NSValue")) && !memcmp(v->w, o->w, 16);
}
static const host_method nsvalue_i[] = {
    {"pointerValue", val_pointer}, {"nonretainedObjectValue", val_pointer}, {"CGPointValue", val_pair},
    {"CGSizeValue", val_pair}, {"CGRectValue", val_rect}, {"rangeValue", val_range}, {"getValue:", val_getValue},
    {"isEqual:", val_isEqual}, {"isEqualToValue:", val_isEqual}, {NULL, NULL}};
static const host_method nsvalue_c[] = {
    {"valueWithPointer:", val_withPointer}, {"valueWithNonretainedObject:", val_withPointer},
    {"valueWithCGPoint:", val_withCGPoint}, {"valueWithCGSize:", val_withCGPoint},
    {"valueWithCGRect:", val_withCGRect}, {"valueWithRange:", val_withRange}, {NULL, NULL}};

// NSCharacterSet: bitmap of the ASCII range; non-ASCII characters are members only of inverted sets.
typedef struct ns_charset_s {
    objc_class *isa;
    uint8_t bits[16];
    int inverted;
} ns_charset_t;
static ns_charset_t *cs_new(objc_class *cls, int (*pred)(int), const char *chars) {
    ns_charset_t *c = (ns_charset_t *)class_createInstance(cls ? cls : CLS("NSCharacterSet"));
    for (int ch = 0; ch < 128; ch++)
        if ((pred && pred(ch)) || (chars && ch && strchr(chars, ch)))
            c->bits[ch >> 3] |= 1 << (ch & 7);
    return c;
}
static int cs_has(ns_charset_t *c, uint32_t ch) {
    int in = ch < 128 && (c->bits[ch >> 3] >> (ch & 7) & 1);
    return c->inverted ? !in : in;
}
static int p_space(int c) { return c == ' ' || c == '\t'; }
static int p_spacenl(int c) { return isspace(c); }
static int p_nl(int c) { return c == '\n' || c == '\r'; }
static int p_alnum(int c) { return isalnum(c); }
static int p_digit(int c) { return isdigit(c); }
static int p_alpha(int c) { return isalpha(c); }
static int p_punct(int c) { return ispunct(c); }
static int p_upper(int c) { return isupper(c); }
static int p_lower(int c) { return islower(c); }
static int p_none(int c) { return 0; }
static id cs_whitespace(objc_class *c, SEL s) { return cs_new(c, p_space, NULL); }
static id cs_whitespaceNl(objc_class *c, SEL s) { return cs_new(c, p_spacenl, NULL); }
static id cs_newline(objc_class *c, SEL s) { return cs_new(c, p_nl, NULL); }
static id cs_alnum(objc_class *c, SEL s) { return cs_new(c, p_alnum, NULL); }
static id cs_digit(objc_class *c, SEL s) { return cs_new(c, p_digit, NULL); }
static id cs_letter(objc_class *c, SEL s) { return cs_new(c, p_alpha, NULL); }
static id cs_punct(objc_class *c, SEL s) { return cs_new(c, p_punct, NULL); }
static id cs_upper(objc_class *c, SEL s) { return cs_new(c, p_upper, NULL); }
static id cs_lower(objc_class *c, SEL s) { return cs_new(c, p_lower, NULL); }
static id cs_illegal(objc_class *c, SEL s) { return cs_new(c, p_none, NULL); }
static id cs_withString(objc_class *c, SEL s, id str) { return cs_new(c, NULL, ns_cstr(str)); }
static id cs_withRange(objc_class *c, SEL s, uint32_t loc, uint32_t len) {
    ns_charset_t *r = cs_new(c, NULL, NULL);
    for (uint32_t ch = loc; ch < loc + len && ch < 128; ch++)
        r->bits[ch >> 3] |= 1 << (ch & 7);
    return r;
}
static int cs_member(ns_charset_t *c, SEL s, uint32_t ch) { return cs_has(c, ch & 0xFFFF); }
static id cs_inverted(ns_charset_t *c, SEL s) {
    ns_charset_t *r = cs_new(CLS("NSCharacterSet"), NULL, NULL);
    memcpy(r->bits, c->bits, sizeof(r->bits));
    r->inverted = !c->inverted;
    return r;
}
static void cs_addString(ns_charset_t *c, SEL s, id str) {
    for (const char *p = ns_cstr(str); *p; p++)
        if ((unsigned char)*p < 128)
            c->bits[*p >> 3] |= 1 << (*p & 7);
}
static void cs_formUnion(ns_charset_t *c, SEL s, ns_charset_t *o) {
    for (int i = 0; o && i < 16; i++)
        c->bits[i] |= o->bits[i];
}
static const host_method nscharset_i[] = {
    {"characterIsMember:", cs_member}, {"invertedSet", cs_inverted}, {"addCharactersInString:", cs_addString},
    {"formUnionWithCharacterSet:", cs_formUnion}, {"copy", o_self}, {"mutableCopy", o_self}, {NULL, NULL}};
static const host_method nscharset_c[] = {
    {"whitespaceCharacterSet", cs_whitespace}, {"whitespaceAndNewlineCharacterSet", cs_whitespaceNl},
    {"newlineCharacterSet", cs_newline}, {"alphanumericCharacterSet", cs_alnum},
    {"decimalDigitCharacterSet", cs_digit}, {"letterCharacterSet", cs_letter},
    {"punctuationCharacterSet", cs_punct}, {"uppercaseLetterCharacterSet", cs_upper},
    {"lowercaseLetterCharacterSet", cs_lower}, {"illegalCharacterSet", cs_illegal},
    {"controlCharacterSet", cs_illegal}, {"characterSetWithCharactersInString:", cs_withString},
    {"characterSetWithRange:", cs_withRange}, {NULL, NULL}};

// NSString methods that take a character set
static uint32_t *utf8_to_u32(const char *s, uint32_t *n) {
    uint32_t len = 0, *o = malloc((strlen(s) + 1) * 4);
    for (const unsigned char *p = (const unsigned char *)s; *p;)
        o[len++] = utf8_next(&p);
    *n = len;
    return o;
}
static id u32_to_str(const uint32_t *u, uint32_t n) {
    char *o = malloc(n * 4 + 1), *q = o;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = u[i];
        if (c < 0x80)
            *q++ = c;
        else if (c < 0x800)
            *q++ = 0xC0 | c >> 6, *q++ = 0x80 | (c & 0x3F);
        else if (c < 0x10000)
            *q++ = 0xE0 | c >> 12, *q++ = 0x80 | ((c >> 6) & 0x3F), *q++ = 0x80 | (c & 0x3F);
        else
            *q++ = 0xF0 | c >> 18, *q++ = 0x80 | ((c >> 12) & 0x3F), *q++ = 0x80 | ((c >> 6) & 0x3F), *q++ = 0x80 | (c & 0x3F);
    }
    *q = 0;
    id r = ns_str(o);
    free(o);
    return r;
}
static id sx_trimmingSet(id self, SEL s, ns_charset_t *set) {
    if (!set)
        return self;
    uint32_t n, *u = utf8_to_u32(ns_cstr(self), &n), a = 0, b = n;
    while (a < b && cs_has(set, u[a]))
        a++;
    while (b > a && cs_has(set, u[b - 1]))
        b--;
    id r = u32_to_str(u + a, b - a);
    free(u);
    return r;
}
static void sx_rangeOfCharacterFromSet(ns_range *r, id self, SEL s, ns_charset_t *set) {
    uint32_t n, *u = utf8_to_u32(ns_cstr(self), &n), idx = 0;
    *r = (ns_range){NS_NOT_FOUND, 0};
    for (uint32_t i = 0; set && i < n; idx += u[i] > 0xFFFF ? 2 : 1, i++)
        if (cs_has(set, u[i])) {
            *r = (ns_range){idx, u[i] > 0xFFFF ? 2 : 1};
            break;
        }
    free(u);
}
static id sx_componentsSeparatedBySet(id self, SEL s, ns_charset_t *set) {
    uint32_t n, *u = utf8_to_u32(ns_cstr(self), &n), start = 0;
    id a = ns_array();
    for (uint32_t i = 0; i <= n; i++)
        if (i == n || (set && cs_has(set, u[i]))) {
            ns_array_add(a, u32_to_str(u + start, i - start));
            start = i + 1;
        }
    free(u);
    return a;
}

// NSException: logged, not thrown (the port has no ObjC exception unwinding)
typedef struct {
    objc_class *isa;
    id name, reason, userInfo;
} ns_exception_t;
static id ex_new(id c, SEL s, id name, id reason, id info) {
    ns_exception_t *e = (ns_exception_t *)class_createInstance(CLS("NSException"));
    e->name = name, e->reason = reason, e->userInfo = info;
    return e;
}
static id ex_init(ns_exception_t *e, SEL s, id name, id reason, id info) {
    e->name = name, e->reason = reason, e->userInfo = info;
    return e;
}
static void ex_raiseFormat(id c, SEL s, id name, id fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    id r = format_v(ns_cstr(fmt), ap);
    va_end(ap);
    l_error("NSException raise: %s: %s", ns_cstr(name), ns_cstr(r));
}
static void ex_raise(ns_exception_t *e, SEL s) { l_error("NSException raise: %s: %s", ns_cstr(e->name), ns_cstr(e->reason)); }
static id ex_name(ns_exception_t *e, SEL s) { return e->name; }
static id ex_reason(ns_exception_t *e, SEL s) { return e->reason; }
static id ex_userInfo(ns_exception_t *e, SEL s) { return e->userInfo; }
static const host_method nsexception_i[] = {
    {"initWithName:reason:userInfo:", ex_init}, {"raise", ex_raise}, {"name", ex_name}, {"reason", ex_reason},
    {"userInfo", ex_userInfo}, {"description", ex_reason}, {NULL, NULL}};
static const host_method nsexception_c[] = {
    {"exceptionWithName:reason:userInfo:", ex_new}, {"raise:format:", ex_raiseFormat}, {NULL, NULL}};

// NSError (more)
typedef struct {
    objc_class *isa;
    id domain;
    int code;
    id userInfo;
} ns_error_t;
static id er_errorWithDomain(id c, SEL s, id domain, int code, id info) {
    ns_error_t *e = (ns_error_t *)class_createInstance(CLS("NSError"));
    e->domain = domain, e->code = code, e->userInfo = info;
    return e;
}
static id er_init(ns_error_t *e, SEL s, id domain, int code, id info) {
    e->domain = domain, e->code = code, e->userInfo = info;
    return e;
}
static int er_code(ns_error_t *e, SEL s) { return e->code; }
static id er_domain(ns_error_t *e, SEL s) { return e->domain ? e->domain : ns_str("NSCocoaErrorDomain"); }
static id er_userInfo(ns_error_t *e, SEL s) { return e->userInfo; }
static const host_method nserror_ext_i[] = {
    {"initWithDomain:code:userInfo:", er_init}, {"code", er_code}, {"domain", er_domain},
    {"userInfo", er_userInfo}, {"localizedFailureReason", er_desc}, {"description", er_desc}, {NULL, NULL}};
static const host_method nserror_ext_c[] = {{"errorWithDomain:code:userInfo:", er_errorWithDomain}, {NULL, NULL}};

// NSThread (more): detachNewThreadSelector:toTarget:withObject: runs on a real pthread
typedef struct {
    id target;
    SEL sel;
    id arg;
} thread_start_t;
static void *thread_entry(void *p) {
    thread_start_t t = *(thread_start_t *)p;
    free(p);
    msg1(t.target, t.sel, (uint32_t)t.arg);
    extern void gles_thread_exit(void);
    gles_thread_exit();
    return NULL;
}
static void th_detach(id c, SEL s, SEL sel, id target, id arg) {
    thread_start_t *t = malloc(sizeof(*t));
    *t = (thread_start_t){target, sel, arg};
    pthread_t th;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 2 * 1024 * 1024); // see GUEST_THREAD_STACK in darwin.c
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &a, thread_entry, t);
}
extern int gles_yield_begin(void);
extern void gles_yield_end(int);
SOFTFP static void th_sleepForTimeInterval(id c, SEL s, double t) {
    int g = gles_yield_begin();
    if (t > 0)
        sceKernelDelayThread((SceUInt)(t * 1e6));
    else
        sceKernelDelayThread(100);
    gles_yield_end(g);
}
static void th_sleepUntilDate(id c, SEL s, ns_date_t *d) {
    double t = d ? d->t - now_ref() : 0;
    int g = gles_yield_begin();
    if (t > 0)
        sceKernelDelayThread((SceUInt)(t * 1e6));
    gles_yield_end(g);
}
static id th_currentThread(id c, SEL s) { return dummy_singleton("NSThread"); }
static id th_threadDictionary(id self, SEL s) {
    static id d;
    if (!d)
        d = class_createInstance(CLS("NSMutableDictionary"));
    return d;
}
// NSThread instances (host class of 16 bytes: isa + target, selector, argument)
typedef struct {
    void *isa;
    id target;
    SEL sel;
    id arg;
} ns_thread_t;
static id th_initWithTarget(ns_thread_t *self, SEL s, id target, SEL sel, id arg) {
    if (!self)
        return NULL;
    self->target = target;
    self->sel = sel;
    self->arg = arg;
    return (id)self;
}
// Selector whose NSThreads run synchronously on the starting thread (set by patch.c): avoids races a game's
// loader thread has with the main thread here that it did not have on iOS.
const char *foundation_sync_thread_sel;
static void th_start(ns_thread_t *self, SEL s) {
    if (!self || !self->target || !self->sel)
        return;
    l_info("NSThread: start [%s %s]", class_getName(object_getClass(self->target)), self->sel);
    if (self->arg && object_respondsTo(self->arg, sel_intern("run")))
        l_debug("NSThread: job fn 0x%X arg %p", (unsigned)(msg(self->arg, "run") - MACHO_SLIDE), (void *)msg(self->arg, "arg"));
    if (foundation_sync_thread_sel && !strcmp(self->sel, foundation_sync_thread_sel)) {
        id t = self->target, a = self->arg;
        SEL sel = self->sel;
        self->target = NULL;
        msg1(t, sel, (uint32_t)a);
        l_info("NSThread: [%s] done (ran synchronously)", sel);
        return;
    }
    th_detach(NULL, NULL, self->sel, self->target, self->arg);
    self->target = NULL; // started once
}
// -[NSObject performSelectorInBackground:withObject:] (instance and class receivers)
static void o_performInBackground(id self, SEL s, SEL sel, id arg) { th_detach(NULL, NULL, sel, self, arg); }
static const host_method nsobject_bg_i[] = {{"performSelectorInBackground:withObject:", o_performInBackground}, {NULL, NULL}};

// iOS 5-9 era methods games rely on (a nil result was dereferenced on the console)
// -/+methodForSelector: returns the IMP (the game calls it as a function pointer: nil = jump to 0)
static void *o_methodForSelector(id self, SEL s, SEL sel) {
    void *imp = class_lookup(object_getClass(self), sel);
    return imp ? imp : (void *)objc_nil_imp;
}
static void *o_instanceMethodForSelector(id cls, SEL s, SEL sel) {
    void *imp = class_lookup((objc_class *)cls, sel);
    return imp ? imp : (void *)objc_nil_imp;
}
static const host_method nsobject_ios9_i[] = {{"methodForSelector:", o_methodForSelector}, {NULL, NULL}};
static const host_method nsobject_ios9_c[] = {{"methodForSelector:", o_methodForSelector},
                                              {"instanceMethodForSelector:", o_instanceMethodForSelector},
                                              {NULL, NULL}};
// -initWithFormat:arguments: / +stringWithFormat:arguments: - Darwin's va_list is a plain pointer to the arguments,
// newlib's is a struct holding that pointer
static id s_formatArgs(id self, SEL s, id fmt, void *args) {
    va_list ap;
    memcpy(&ap, &args, sizeof(void *));
    return format_v(ns_cstr(fmt), ap);
}
static id s_formatLocaleArgs(id self, SEL s, id fmt, id locale, void *args) { return s_formatArgs(self, s, fmt, args); }
static const host_method nsstring_ios9_i[] = {{"initWithFormat:arguments:", s_formatArgs},
                                              {"initWithFormat:locale:arguments:", s_formatLocaleArgs},
                                              {NULL, NULL}};
static const host_method nsstring_ios9_c[] = {{"stringWithFormat:arguments:", s_formatArgs}, {NULL, NULL}};
static id b_bundleForClass(id c, SEL s, id cls) { return (id)msg((id)CLS("NSBundle"), "mainBundle"); }
static const host_method nsbundle_ios9_c[] = {{"bundleForClass:", b_bundleForClass},
                                              {"bundleWithIdentifier:", b_bundleForClass}, {NULL, NULL}};
// -operatingSystemVersion: NSOperatingSystemVersion {major, minor, patch} returned in memory (objc_msgSend_stret)
static void pi_operatingSystemVersion(int32_t *ret, id self, SEL s) { ret[0] = 9, ret[1] = 3, ret[2] = 0; }
static int pi_isAtLeast(id self, SEL s, int32_t major, int32_t minor, int32_t patch) { return major <= 9; }
static const host_method nsprocessinfo_ios9_i[] = {{"operatingSystemVersion", pi_operatingSystemVersion},
                                                   {"isOperatingSystemAtLeastVersion:", pi_isAtLeast},
                                                   {"isLowPowerModeEnabled", o_zero}, {NULL, NULL}};

static const host_method nsthread_ext_c[] = {
    {"detachNewThreadSelector:toTarget:withObject:", th_detach}, {"sleepForTimeInterval:", th_sleepForTimeInterval},
    {"sleepUntilDate:", th_sleepUntilDate}, {"currentThread", th_currentThread}, {"mainThread", th_currentThread},
    {"setThreadPriority:", o_one}, {NULL, NULL}};
static const host_method nsthread_ext_i[] = {
    {"threadDictionary", th_threadDictionary}, {"setName:", o_void}, {"name", er_desc},
    {"initWithTarget:selector:object:", th_initWithTarget}, {"start", th_start}, {"setStackSize:", o_void},
    {"setThreadPriority:", o_one}, {"cancel", o_void}, {"isCancelled", o_zero}, {"isFinished", o_zero},
    {"isExecuting", o_one}, {"main", o_void}, {NULL, NULL}};

// ---------------------------------------------------------------- CADisplayLink

// Fired from the run loop (foundation_run_timers) every frameInterval / 60 s.
typedef struct {
    objc_class *isa;
    id target;
    SEL sel;
    int interval, paused, valid, scheduled;
    uint64_t next, last;
} ca_link_t;
#define MAX_LINKS 8
static ca_link_t *links[MAX_LINKS];

static id dl_create(id c, SEL s, id target, SEL sel) {
    ca_link_t *l = (ca_link_t *)class_createInstance(CLS("CADisplayLink"));
    l->target = target, l->sel = sel, l->interval = 1, l->valid = 1;
    return l;
}
static void dl_add(ca_link_t *l, SEL s, id runloop, id mode) {
    for (int i = 0; i < MAX_LINKS; i++)
        if (links[i] == l)
            return;
    for (int i = 0; i < MAX_LINKS; i++)
        if (!links[i] || !links[i]->valid) {
            links[i] = l;
            l->scheduled = 1;
            l->next = sceKernelGetProcessTimeWide();
            l_info("CADisplayLink: [%s %s] every %d frame(s)", class_getName(object_getClass(l->target)), l->sel,
                   l->interval);
            return;
        }
    l_error("CADisplayLink: too many display links");
}
static void dl_remove(ca_link_t *l, SEL s, id runloop, id mode) { l->scheduled = 0; }
static void dl_invalidate(ca_link_t *l, SEL s) { l->valid = 0, l->scheduled = 0; }
static void dl_setFrameInterval(ca_link_t *l, SEL s, int n) { l->interval = n > 0 ? n : 1; }
static int dl_frameInterval(ca_link_t *l, SEL s) { return l->interval; }
static void dl_setPaused(ca_link_t *l, SEL s, int p) { l->paused = p & 0xFF; }
static int dl_isPaused(ca_link_t *l, SEL s) { return l->paused; }
SOFTFP static double dl_timestamp(ca_link_t *l, SEL s) { return l->last / 1e6; }
SOFTFP static double dl_duration(ca_link_t *l, SEL s) { return l->interval / 60.0; }

void foundation_run_displaylinks(void) {
    uint64_t now = sceKernelGetProcessTimeWide();
    for (int i = 0; i < MAX_LINKS; i++) {
        ca_link_t *l = links[i];
        if (!l || !l->valid || !l->scheduled || l->paused || l->next > now)
            continue;
        uint64_t period = (uint64_t)(l->interval * 16667);
        l->next += period;
        if (l->next < now)
            l->next = now + period;
        l->last = now;
        msg1(l->target, l->sel, (uint32_t)l);
    }
}
uint64_t foundation_next_displaylink(void) {
    uint64_t best = 0;
    for (int i = 0; i < MAX_LINKS; i++) {
        ca_link_t *l = links[i];
        if (l && l->valid && l->scheduled && !l->paused && (!best || l->next < best))
            best = l->next;
    }
    return best;
}
static const host_method cadisplaylink_i[] = {
    {"addToRunLoop:forMode:", dl_add}, {"removeFromRunLoop:forMode:", dl_remove}, {"invalidate", dl_invalidate},
    {"setFrameInterval:", dl_setFrameInterval}, {"frameInterval", dl_frameInterval}, {"setPaused:", dl_setPaused},
    {"isPaused", dl_isPaused}, {"timestamp", dl_timestamp}, {"duration", dl_duration}, {NULL, NULL}};
static const host_method cadisplaylink_c[] = {{"displayLinkWithTarget:selector:", dl_create}, {NULL, NULL}};

// ---------------------------------------------------------------- C functions

static id cfx_StringCreateWithCString(void *a, const char *c, uint32_t enc) { return c ? ns_str(c) : NULL; }
static id cfx_StringCreateWithBytes(void *a, const char *b, uint32_t n, uint32_t enc, int ext) {
    return sx_initWithBytes(class_createInstance(CLS("NSString")), NULL, b, n, enc == 0x100 ? 10 : enc);
}
static id cfx_StringCreateCopy(void *a, id s) { return ns_str(ns_cstr(s)); }
static id cfx_StringCreateMutable(void *a, int max) { return ns_mstr(""); }
static id cfx_StringCreateMutableCopy(void *a, int max, id s) { return ns_mstr(ns_cstr(s)); }
static void cfx_StringAppend(id s, id o) { ms_append(s, NULL, o); }
static void cfx_StringAppendCString(id s, const char *c, uint32_t enc) { ms_append(s, NULL, ns_str(c)); }
static void cfx_StringAppendCharacters(id s, const uint16_t *u, uint32_t n) {
    ms_append(s, NULL, sx_initWithBytes(class_createInstance(CLS("NSString")), NULL, (const char *)u, n * 2, 10));
}
static void cfx_StringAppendFormat(id s, id opts, id fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    id f = format_v(ns_cstr(fmt), ap);
    va_end(ap);
    ms_append(s, NULL, f);
}
static id cfx_StringCreateWithFormat(void *a, id opts, id fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    id f = format_v(ns_cstr(fmt), ap);
    va_end(ap);
    return f;
}
// The guest passes its va_list (a pointer to the stacked words), same layout as ours.
static id cfx_StringCreateWithFormatAndArguments(void *a, id opts, id fmt, va_list ap) { return format_v(ns_cstr(fmt), ap); }
static void f_NSLogv(id fmt, va_list ap) { l_info("NSLog: %s", ns_cstr(format_v(ns_cstr(fmt), ap))); }
static uint32_t cfx_StringGetLength(id s) { return utf16_len(ns_cstr(s)); }
static uint32_t cfx_StringGetCharacterAtIndex(id s, uint32_t i) { return sx_characterAtIndex(s, NULL, i); }
static void cfx_StringGetCharacters(id s, uint32_t loc, uint32_t len, uint16_t *buf) { sx_getCharacters(s, NULL, buf, loc, len); }
static int cfx_StringGetCString(id s, char *buf, int size, uint32_t enc) {
    const char *c = ns_cstr(s);
    if ((int)strlen(c) >= size)
        return 0;
    strcpy(buf, c);
    return 1;
}
static const char *cfx_StringGetCStringPtr(id s, uint32_t enc) { return s ? ns_cstr(s) : NULL; }
static void *cfx_null(void) { return NULL; }
// CFPreferences (app domain) share the NSUserDefaults store
static id cfx_PreferencesCopyAppValue(id key, id app) {
    ud_load();
    return d_objectForKey(ud_dict, NULL, key);
}
static void cfx_PreferencesSetAppValue(id key, id val, id app) {
    ud_load();
    ud_setObject(NULL, NULL, val, key);
}
static int cfx_PreferencesAppSynchronize(id app) {
    ud_save();
    return 1;
}
static id cfx_DataCreateWithBytesNoCopy(void *a, const void *b, int n, void *dealloc) { return ns_data(b, n); }
SOFTFP static double cfx_CACurrentMediaTime(void) { return sceKernelGetProcessTimeWide() / 1e6; }
// CFIndex CFStringGetBytes(str, CFRange range, enc, lossByte, isExternal, buffer, maxBufLen, *usedBufLen)
static int cfx_StringGetBytes(id s, uint32_t loc, uint32_t len, uint32_t enc, uint32_t loss, int ext, uint8_t *buf,
                              int max, int *used) {
    const char *a = u16_ptr(ns_cstr(s), loc), *b = u16_ptr(a, len);
    int n = b - a;
    if (buf) {
        if (n > max)
            n = max;
        memcpy(buf, a, n);
    }
    if (used)
        *used = n;
    return len;
}
static int cfx_StringGetIntValue(id s) { return atoi(ns_cstr(s)); }
static int cfx_StringCompare(id a, id b, uint32_t opts) { return s_compareOptions(a, NULL, b, opts); }
static int cfx_StringCompareWithOptions(id a, id b, uint32_t loc, uint32_t len, uint32_t opts) {
    return s_compareOptions(sx_substringWithRange(a, NULL, loc, len), NULL, b, opts);
}
static int cfx_StringHasSuffix(id a, id b) { return sx_hasSuffix(a, NULL, b); }
static int cfx_StringHasPrefix(id a, id b) { return s_hasPrefix(a, NULL, b); }
// CFRange CFStringFind(str, find, opts): 8-byte struct returned through r0
static void cfx_StringFind(ns_range *r, id s, id f, uint32_t opts) { sx_rangeOfStringOptions(r, s, NULL, f, opts); }
static id cfx_StringCreateWithSubstring(void *a, id s, uint32_t loc, uint32_t len) { return sx_substringWithRange(s, NULL, loc, len); }
static void cfx_StringDelete(id s, uint32_t loc, uint32_t len) { ms_delete(s, NULL, loc, len); }
static void cfx_StringUppercase(id s, void *loc) { str_set(s, strdup(ns_cstr(sx_uppercase(s, NULL)))); }
static void cfx_StringLowercase(id s, void *loc) { str_set(s, strdup(ns_cstr(sx_lowercase(s, NULL)))); }
static id cfx_ConvertEncodingToIANA(uint32_t enc) { return ns_str("utf-8"); }
static uint32_t cfx_ConvertNSEncoding(uint32_t enc) { return 0x08000100; }
static uint32_t cfx_GetSystemEncoding(void) { return 0; }

static id cfx_BundleGetMainBundle(void) { return b_mainBundle(NULL, NULL); }
static id cfx_BundleCopyBundleURL(id b) { return bx_bundleURL(b, NULL); }
static id cfx_BundleCopyResourcesDirectoryURL(id b) { return bx_bundleURL(b, NULL); }
static id cfx_BundleCopyResourceURL(id b, id name, id type, id dir) {
    id p = bx_pathForResourceInDir(b_mainBundle(NULL, NULL), NULL, name, type, dir);
    return p ? url_new(p) : NULL;
}
static id cfx_BundleGetValueForInfoDictionaryKey(id b, id key) { return bx_objectForInfoDictionaryKey(b, NULL, key); }
static id cfx_BundleGetInfoDictionary(id b) { return bx_infoDictionary(b, NULL); }
static id cfx_BundleCopyBundleLocalizations(id b) { return bx_preferredLocalizations(b, NULL); }
static id cfx_BundleGetIdentifier(id b) { return ns_str(GAME_BUNDLE_ID); }

static id cfx_URLCreateCopyDeletingLastPathComponent(void *a, ns_url_t *u) { return ux_deletingLastPathComponent(u, NULL); }
static id cfx_URLCreateCopyAppendingPathComponent(void *a, ns_url_t *u, id c, int dir) { return ux_appendingPathComponent(u, NULL, c); }
static int cfx_URLGetFileSystemRepresentation(ns_url_t *u, int resolve, char *buf, int max) {
    if (!u)
        return 0;
    snprintf(buf, max, "%s", ns_cstr(u->path));
    return 1;
}
static id cfx_URLCopyPathExtension(ns_url_t *u) { return ux_pathExtension(u, NULL); }
static id cfx_URLCopyFileSystemPath(ns_url_t *u, int style) { return u ? u->path : NULL; }
static id cfx_URLGetString(ns_url_t *u) { return u ? u->path : NULL; }
static id cfx_URLCreateWithString(void *a, id s, id base) { return url_new(s); }
static id cfx_URLCreateWithFileSystemPath(void *a, id s, int style, int dir) { return url_new(s); }
static id cfx_URLCreateStringByAddingPercentEscapes(void *a, id s, id leave, id add, uint32_t enc) {
    const char *p = ns_cstr(s), *extra = add ? ns_cstr(add) : "";
    char *o = malloc(strlen(p) * 3 + 1), *q = o;
    for (; *p; p++) {
        unsigned char c = *p;
        if (isalnum(c) || (strchr("-_.~/:?=&", c) && !strchr(extra, c)))
            *q++ = c;
        else
            q += sprintf(q, "%%%02X", c);
    }
    *q = 0;
    id r = ns_str(o);
    free(o);
    return r;
}
static id cfx_URLCreateStringByReplacingPercentEscapes(void *a, id s, id leave, uint32_t enc) {
    const char *p = ns_cstr(s);
    char *o = malloc(strlen(p) + 1), *q = o;
    for (; *p; p++) {
        unsigned int c;
        if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2]) && sscanf(p + 1, "%2x", &c) == 1)
            *q++ = c, p += 2;
        else
            *q++ = *p;
    }
    *q = 0;
    id r = ns_str(o);
    free(o);
    return r;
}

static id cfx_LocaleCopyCurrent(void) { return loc_current(NULL, NULL); }
static id cfx_LocaleCopyPreferredLanguages(void) { return loc_preferredLanguages(NULL, NULL); }
static id cfx_LocaleGetValue(id l, id key) { return loc_objectForKey(l, NULL, key); }
static id cfx_LocaleGetIdentifier(id l) { return loc_identifier(l, NULL); }

static id cfx_DictionaryCreateMutable(void *a, int cap, void *kcb, void *vcb) {
    return class_createInstance(CLS("NSMutableDictionary"));
}
static id cfx_DictionaryCreate(void *a, id *k, id *v, int n, void *kcb, void *vcb) {
    return dx_dictionaryWithObjectsKeysCount(CLS("NSDictionary"), NULL, v, k, n);
}
static id cfx_DictionaryCreateMutableCopy(void *a, int cap, ns_dict_t *d) { return dx_mutableCopy(d, NULL); }
static id cfx_DictionaryGetValue(ns_dict_t *d, id k) { return d ? d_objectForKey(d, NULL, k) : NULL; }
static void cfx_DictionarySetValue(ns_dict_t *d, id k, id v) { dict_set(d, k, v); }
static void cfx_DictionaryRemoveValue(ns_dict_t *d, id k) { d_removeObjectForKey(d, NULL, k); }
static int cfx_DictionaryGetCount(ns_dict_t *d) { return d ? d->count : 0; }
static int cfx_DictionaryContainsKey(ns_dict_t *d, id k) { return d && d_objectForKey(d, NULL, k) != NULL; }

static id cfx_DataCreate(void *a, const void *b, int n) { return ns_data(b, n); }
static const void *cfx_DataGetBytePtr(ns_data_t *d) { return d ? d->bytes : NULL; }
static int cfx_DataGetLength(ns_data_t *d) { return d ? d->len : 0; }
static id cfx_DataCreateMutable(void *a, int cap) { return data_new(CLS("NSMutableData"), NULL, 0); }
static void cfx_DataAppendBytes(ns_data_t *d, const void *b, int n) { data_append(d, b, n); }

// CFNumberType: 1 SInt8 2 SInt16 3 SInt32 4 SInt64 5 Float32 6 Float64 7 char 8 short 9 int 10 long 11 longlong
// 12 float 13 double 14 CFIndex 15 NSInteger 16 CGFloat
static int cfx_NumberGetValue(ns_number_t *n, int type, void *out) {
    if (!n)
        return 0;
    switch (type) {
    case 1: case 7: *(int8_t *)out = (int8_t)n->i; break;
    case 2: case 8: *(int16_t *)out = (int16_t)n->i; break;
    case 4: case 11: *(int64_t *)out = n->is_float ? (int64_t)n->d : n->i; break;
    case 5: case 12: case 16: *(float *)out = n->is_float ? (float)n->d : (float)n->i; break;
    case 6: case 13: *(double *)out = n->is_float ? n->d : (double)n->i; break;
    default: *(int32_t *)out = n->is_float ? (int32_t)n->d : (int32_t)n->i; break;
    }
    return 1;
}
static int cfx_NumberGetType(ns_number_t *n) { return n && n->is_float ? 6 : 4; }
static id cfx_NumberCreate(void *a, int type, const void *p) {
    ns_number_t *n = num_new();
    switch (type) {
    case 1: case 7: n->i = *(int8_t *)p; break;
    case 2: case 8: n->i = *(int16_t *)p; break;
    case 4: case 11: n->i = *(int64_t *)p; break;
    case 5: case 12: case 16: n->is_float = 1, n->d = *(float *)p; break;
    case 6: case 13: n->is_float = 1, n->d = *(double *)p; break;
    default: n->i = *(int32_t *)p; break;
    }
    if (n->is_float)
        n->i = (long long)n->d;
    else
        n->d = (double)n->i;
    return n;
}
static int cfx_NumberIsFloatType(ns_number_t *n) { return n && n->is_float; }
static id cfx_NumberFormatterCreate(void *a, id loc, int style) { return class_createInstance(CLS("NSNumberFormatter")); }
static id cfx_NumberFormatterCreateNumberFromString(void *a, id f, id s, void *range, int opts) {
    return n_numberWithDouble(NULL, NULL, atof(ns_cstr(s)));
}

static id cfx_Retain(id o) { return o; }
static id cfx_MakeCollectable(id o) { return o; }
static void cfx_Show(id o) { l_info("CFShow: %s", o ? ns_cstr((id)msg(o, "description")) : "(null)"); }
static int cfx_Equal(id a, id b) { return a == b || (a && b && msg1(a, "isEqual:", (uint32_t)b)); }
static uint32_t cfx_Hash(id o) { return o ? msg(o, "hash") : 0; }
static id cfx_CopyDescription(id o) { return o ? (id)msg(o, "description") : NULL; }
static id cfx_ArrayCreateMutableCopy(void *a, int cap, ns_array_t *src) { return a_arrayWithArray(CLS("NSMutableArray"), NULL, src); }
static id cfx_ArrayCreate(void *a, id *v, int n, void *cb) { return ax_arrayWithObjectsCount(CLS("NSArray"), NULL, v, n); }
static void cfx_ArrayInsertValueAtIndex(ns_array_t *a, int i, id v) { a_insertObject(a, NULL, v, i); }
static void cfx_ArrayRemoveValueAtIndex(ns_array_t *a, int i) { a_removeObjectAtIndex(a, NULL, i); }
static void cfx_ArraySetValueAtIndex(ns_array_t *a, int i, id v) {
    if ((uint32_t)i == a->count)
        arr_add(a, v);
    else
        ax_replace(a, NULL, i, v);
}
// CFArraySortValues(array, CFRange, comparator(a, b, ctx), ctx)
static void cfx_ArraySortValues(ns_array_t *a, uint32_t loc, uint32_t len, void *fn, void *ctx) {
    if (loc >= a->count)
        return;
    if (loc + len > a->count)
        len = a->count - loc;
    sort_fn = fn, sort_ctx = ctx;
    if (len > 1)
        qsort(a->items + loc, len, sizeof(id), sort_cmp_fn);
}
static id cfx_RunLoopGetMain(void) { return dummy_singleton("NSRunLoop"); }
static void cfx_noop(void) {}
static uint32_t cfx_GetTypeID(id o) { return (uint32_t)object_getClass(o); }
static uint32_t cfx_StringGetTypeID(void) { return (uint32_t)CLS("NSString"); }
static uint32_t cfx_NumberGetTypeID(void) { return (uint32_t)CLS("NSNumber"); }
static uint32_t cfx_DictionaryGetTypeID(void) { return (uint32_t)CLS("NSDictionary"); }
static uint32_t cfx_ArrayGetTypeID(void) { return (uint32_t)CLS("NSArray"); }
static uint32_t cfx_DataGetTypeID(void) { return (uint32_t)CLS("NSData"); }
static uint32_t cfx_BooleanGetTypeID(void) { return (uint32_t)CLS("NSNumber"); }
static int cfx_BooleanGetValue(id b) { return b && (msg(b, "boolValue") & 0xFF); }

static id cfx_UUIDCreate(void *a) { return pi_guid(NULL, NULL); }
static id cfx_UUIDCreateString(void *a, id u) { return u; }

// Objective-C runtime helpers
static SEL f_sel_registerName(const char *n) { return sel_intern(n); }
static const char *f_sel_getName(SEL s) { return s; }
static SEL f_NSSelectorFromString(id s) { return s ? sel_intern(strdup(ns_cstr(s))) : NULL; }
static id f_NSStringFromSelector(SEL s) { return s ? ns_str(s) : NULL; }
static id f_NSStringFromClass(objc_class *c) { return c ? ns_str(class_getName(c)) : NULL; }
static id f_NSHomeDirectory(void) {
    char p[256];
    snprintf(p, sizeof(p), "%s", DATA_PATH);
    p[strlen(p) - 1] = 0;
    return ns_str(p);
}
static id f_NSTemporaryDirectory(void) {
    mkdirs(DATA_PATH "tmp");
    return ns_str(DATA_PATH "tmp/");
}
static int32_t f_OSAtomicAdd32(int32_t v, volatile int32_t *p) { return __sync_add_and_fetch(p, v); }
static int32_t f_OSAtomicIncrement32(volatile int32_t *p) { return __sync_add_and_fetch(p, 1); }
static int32_t f_OSAtomicDecrement32(volatile int32_t *p) { return __sync_sub_and_fetch(p, 1); }
static int f_OSAtomicCompareAndSwap32(int32_t o, int32_t n, volatile int32_t *p) { return __sync_bool_compare_and_swap(p, o, n); }
static int f_OSAtomicCompareAndSwapPtr(void *o, void *n, void *volatile *p) { return __sync_bool_compare_and_swap(p, o, n); }

// Darwin statfs (struct statfs, 32-bit iOS layout): f_bsize at 4, f_blocks 12, f_bfree 20, f_bavail 28
static int f_statfs(const char *path, uint8_t *buf) {
    memset(buf, 0, 348);
    *(uint32_t *)(buf + 0) = 4096;     // f_bsize (otype)
    *(uint32_t *)(buf + 4) = 4096;     // f_iosize
    *(uint64_t *)(buf + 8) = 1 << 20;  // f_blocks (4 GB)
    *(uint64_t *)(buf + 16) = 1 << 18; // f_bfree (1 GB)
    *(uint64_t *)(buf + 24) = 1 << 18; // f_bavail
    return 0;
}

// Constants
static id k_NSDefaultRunLoopMode, k_NSRunLoopCommonModes, k_NSGenericException, k_NSInternalInconsistencyException,
    k_NSInvalidArgumentException, k_NSRangeException, k_NSLocalizedDescriptionKey, k_NSLocalizedFailureReasonErrorKey,
    k_NSUnderlyingErrorKey, k_NSURLErrorDomain, k_NSCocoaErrorDomain, k_NSGregorianCalendar, k_kCFBundleVersionKey,
    k_kCFBundleIdentifierKey, k_kCFBundleNameKey, k_kEAGLColorFormatRGB565, k_UIAppDidBecomeActive,
    k_UIAppWillResignActive, k_UIAppDidEnterBackground, k_UIAppWillEnterForeground, k_UIAppWillTerminate,
    k_UIAppDidReceiveMemoryWarning, k_UIAppLaunchURL, k_UIAppLaunchRemote, k_UIDeviceOrientationDidChange,
    k_UIKeyboardWillShow, k_UIKeyboardWillHide, k_UIKeyboardDidShow, k_UIKeyboardBounds, k_UIKeyboardFrameEnd,
    k_MPMovieDurationAvailable, k_kCATransitionFade, k_kCATransitionPush, k_kCATransitionMoveIn,
    k_kCATransitionReveal, k_kCATransitionFromLeft, k_kCATransitionFromRight, k_kCATransitionFromTop,
    k_kCATransitionFromBottom, k_kCAMediaTimingFunctionEaseInEaseOut, k_kCAMediaTimingFunctionLinear,
    k_NSURLAuthenticationMethodServerTrust, k_kABPersonFirstName, k_kABPersonLastName, k_kABPersonEmail,
    k_kABPersonPhone, k_kCFBooleanTrue, k_kCFBooleanFalse, k_kCFNull;
static void *k_kCFAllocatorNull, *k_kCFAllocatorSystemDefault, *k_kCFAllocatorMalloc;
static uint32_t k_kCFTypeDictionaryKeyCallBacks[6], k_kCFTypeDictionaryValueCallBacks[5], k_kCFTypeArrayCallBacks[5],
    k_kCFCopyStringDictionaryKeyCallBacks[6];
static double k_NSFoundationVersionNumber = 751.58; // iOS 4.3
static float k_CGPointZero[2], k_CGSizeZero[2], k_CGRectZero[4];
static float k_CGAffineTransformIdentity[6] = {1, 0, 0, 1, 0, 0};

static void foundation_ext_init(void) {
    sync_init();
#define S(var, str) var = ns_str(str)
    S(k_NSFileSize, "NSFileSize");
    S(k_NSFileModificationDate, "NSFileModificationDate");
    S(k_NSFileType, "NSFileType");
    S(k_NSFileTypeDirectory, "NSFileTypeDirectory");
    S(k_NSFileTypeRegular, "NSFileTypeRegular");
    S(k_NSFileSystemSize, "NSFileSystemSize");
    S(k_NSFileSystemFreeSize, "NSFileSystemFreeSize");
    S(k_NSLocaleLanguageCode, "kCFLocaleLanguageCodeKey");
    S(k_NSLocaleCountryCode, "kCFLocaleCountryCodeKey");
    S(k_NSLocaleCurrencyCode, "kCFLocaleCurrencyCodeKey");
    S(k_NSLocaleCurrencySymbol, "kCFLocaleCurrencySymbolKey");
    S(k_kCFLocaleLanguageCode, "kCFLocaleLanguageCodeKey");
    S(k_NSDefaultRunLoopMode, "kCFRunLoopDefaultMode");
    S(k_NSRunLoopCommonModes, "kCFRunLoopCommonModes");
    S(k_NSGenericException, "NSGenericException");
    S(k_NSInternalInconsistencyException, "NSInternalInconsistencyException");
    S(k_NSInvalidArgumentException, "NSInvalidArgumentException");
    S(k_NSRangeException, "NSRangeException");
    S(k_NSLocalizedDescriptionKey, "NSLocalizedDescription");
    S(k_NSLocalizedFailureReasonErrorKey, "NSLocalizedFailureReason");
    S(k_NSUnderlyingErrorKey, "NSUnderlyingError");
    S(k_NSURLErrorDomain, "NSURLErrorDomain");
    S(k_NSCocoaErrorDomain, "NSCocoaErrorDomain");
    S(k_NSGregorianCalendar, "gregorian");
    S(k_kCFBundleVersionKey, "CFBundleVersion");
    S(k_kCFBundleIdentifierKey, "CFBundleIdentifier");
    S(k_kCFBundleNameKey, "CFBundleName");
    S(k_kEAGLColorFormatRGB565, "EAGLColorFormatRGB565");
    S(k_UIAppDidBecomeActive, "UIApplicationDidBecomeActiveNotification");
    S(k_UIAppWillResignActive, "UIApplicationWillResignActiveNotification");
    S(k_UIAppDidEnterBackground, "UIApplicationDidEnterBackgroundNotification");
    S(k_UIAppWillEnterForeground, "UIApplicationWillEnterForegroundNotification");
    S(k_UIAppWillTerminate, "UIApplicationWillTerminateNotification");
    S(k_UIAppDidReceiveMemoryWarning, "UIApplicationDidReceiveMemoryWarningNotification");
    S(k_UIAppLaunchURL, "UIApplicationLaunchOptionsURLKey");
    S(k_UIAppLaunchRemote, "UIApplicationLaunchOptionsRemoteNotificationKey");
    S(k_UIDeviceOrientationDidChange, "UIDeviceOrientationDidChangeNotification");
    S(k_UIKeyboardWillShow, "UIKeyboardWillShowNotification");
    S(k_UIKeyboardWillHide, "UIKeyboardWillHideNotification");
    S(k_UIKeyboardDidShow, "UIKeyboardDidShowNotification");
    S(k_UIKeyboardBounds, "UIKeyboardBoundsUserInfoKey");
    S(k_UIKeyboardFrameEnd, "UIKeyboardFrameEndUserInfoKey");
    S(k_MPMovieDurationAvailable, "MPMovieDurationAvailableNotification");
    S(k_kCATransitionFade, "fade");
    S(k_kCATransitionPush, "push");
    S(k_kCATransitionMoveIn, "moveIn");
    S(k_kCATransitionReveal, "reveal");
    S(k_kCATransitionFromLeft, "fromLeft");
    S(k_kCATransitionFromRight, "fromRight");
    S(k_kCATransitionFromTop, "fromTop");
    S(k_kCATransitionFromBottom, "fromBottom");
    S(k_kCAMediaTimingFunctionEaseInEaseOut, "easeInEaseOut");
    S(k_kCAMediaTimingFunctionLinear, "linear");
    S(k_NSURLAuthenticationMethodServerTrust, "NSURLAuthenticationMethodServerTrust");
#undef S
    k_kCFBooleanTrue = n_numberWithBool(NULL, NULL, 1);
    k_kCFBooleanFalse = n_numberWithBool(NULL, NULL, 0);
    k_kCFNull = dummy_singleton("NSNull");
    k_kCFAllocatorNull = k_kCFAllocatorSystemDefault = k_kCFAllocatorMalloc = NULL;
}

#define FX(name, fn) {"_" #name, (uintptr_t)(fn), 0}
#define VX(name, var) {"_" #name, (uintptr_t)&(var), 1}
#define AX(name, arr) {"_" #name, (uintptr_t)(arr), 1}
const import_entry foundation_ext_imports[] = {
    FX(CFStringCreateWithCString, cfx_StringCreateWithCString),
    FX(CFStringCreateWithCStringNoCopy, cfx_StringCreateWithCString),
    FX(CFStringCreateWithBytes, cfx_StringCreateWithBytes), FX(CFStringCreateCopy, cfx_StringCreateCopy),
    FX(CFStringCreateMutable, cfx_StringCreateMutable), FX(CFStringCreateMutableCopy, cfx_StringCreateMutableCopy),
    FX(CFStringAppend, cfx_StringAppend), FX(CFStringAppendCString, cfx_StringAppendCString),
    FX(CFStringAppendCharacters, cfx_StringAppendCharacters), FX(CFStringAppendFormat, cfx_StringAppendFormat),
    FX(CFStringCreateWithFormat, cfx_StringCreateWithFormat),
    FX(CFStringCreateWithFormatAndArguments, cfx_StringCreateWithFormatAndArguments),
    FX(CFStringGetLength, cfx_StringGetLength), FX(CFStringGetCharacterAtIndex, cfx_StringGetCharacterAtIndex),
    FX(CFStringGetCharacters, cfx_StringGetCharacters), FX(CFStringGetCString, cfx_StringGetCString),
    FX(CFStringGetCStringPtr, cfx_StringGetCStringPtr), FX(CFStringGetCharactersPtr, cfx_null),
    FX(CFStringGetBytes, cfx_StringGetBytes), FX(CFStringGetIntValue, cfx_StringGetIntValue),
    FX(CFStringCompare, cfx_StringCompare), FX(CFStringCompareWithOptions, cfx_StringCompareWithOptions),
    FX(CFStringHasSuffix, cfx_StringHasSuffix), FX(CFStringHasPrefix, cfx_StringHasPrefix),
    FX(CFStringFind, cfx_StringFind), FX(CFStringCreateWithSubstring, cfx_StringCreateWithSubstring),
    FX(CFStringDelete, cfx_StringDelete), FX(CFStringUppercase, cfx_StringUppercase),
    FX(CFStringLowercase, cfx_StringLowercase),
    FX(CFStringConvertEncodingToIANACharSetName, cfx_ConvertEncodingToIANA),
    FX(CFStringConvertNSStringEncodingToEncoding, cfx_ConvertNSEncoding),
    FX(CFStringGetSystemEncoding, cfx_GetSystemEncoding),
    FX(CFBundleGetMainBundle, cfx_BundleGetMainBundle), FX(CFBundleCopyBundleURL, cfx_BundleCopyBundleURL),
    FX(CFBundleCopyResourcesDirectoryURL, cfx_BundleCopyResourcesDirectoryURL),
    FX(CFBundleCopyResourceURL, cfx_BundleCopyResourceURL),
    FX(CFBundleGetValueForInfoDictionaryKey, cfx_BundleGetValueForInfoDictionaryKey),
    FX(CFBundleGetInfoDictionary, cfx_BundleGetInfoDictionary),
    FX(CFBundleCopyBundleLocalizations, cfx_BundleCopyBundleLocalizations),
    FX(CFBundleCopyPreferredLocalizationsFromArray, cfx_BundleCopyBundleLocalizations),
    FX(CFBundleGetIdentifier, cfx_BundleGetIdentifier),
    FX(CFURLCreateCopyDeletingLastPathComponent, cfx_URLCreateCopyDeletingLastPathComponent),
    FX(CFURLCreateCopyAppendingPathComponent, cfx_URLCreateCopyAppendingPathComponent),
    FX(CFURLGetFileSystemRepresentation, cfx_URLGetFileSystemRepresentation),
    FX(CFURLCopyPathExtension, cfx_URLCopyPathExtension), FX(CFURLCopyFileSystemPath, cfx_URLCopyFileSystemPath),
    FX(CFURLGetString, cfx_URLGetString), FX(CFURLCreateWithString, cfx_URLCreateWithString),
    FX(CFURLCreateWithFileSystemPath, cfx_URLCreateWithFileSystemPath),
    FX(CFURLCreateStringByAddingPercentEscapes, cfx_URLCreateStringByAddingPercentEscapes),
    FX(CFURLCreateStringByReplacingPercentEscapesUsingEncoding, cfx_URLCreateStringByReplacingPercentEscapes),
    FX(CFURLCreateStringByReplacingPercentEscapes, cfx_URLCreateStringByReplacingPercentEscapes),
    FX(CFLocaleCopyCurrent, cfx_LocaleCopyCurrent), FX(CFLocaleGetSystem, cfx_LocaleCopyCurrent),
    FX(CFLocaleCopyPreferredLanguages, cfx_LocaleCopyPreferredLanguages), FX(CFLocaleGetValue, cfx_LocaleGetValue),
    FX(CFLocaleGetIdentifier, cfx_LocaleGetIdentifier),
    FX(CFDictionaryCreateMutable, cfx_DictionaryCreateMutable), FX(CFDictionaryCreate, cfx_DictionaryCreate),
    FX(CFDictionaryCreateMutableCopy, cfx_DictionaryCreateMutableCopy),
    FX(CFDictionaryGetValue, cfx_DictionaryGetValue), FX(CFDictionarySetValue, cfx_DictionarySetValue),
    FX(CFDictionaryAddValue, cfx_DictionarySetValue), FX(CFDictionaryRemoveValue, cfx_DictionaryRemoveValue),
    FX(CFDictionaryGetCount, cfx_DictionaryGetCount), FX(CFDictionaryContainsKey, cfx_DictionaryContainsKey),
    FX(CFPreferencesCopyAppValue, cfx_PreferencesCopyAppValue), FX(CFPreferencesSetAppValue, cfx_PreferencesSetAppValue),
    FX(CFPreferencesAppSynchronize, cfx_PreferencesAppSynchronize),
    FX(CFDataCreateWithBytesNoCopy, cfx_DataCreateWithBytesNoCopy), FX(CACurrentMediaTime, cfx_CACurrentMediaTime),
    FX(CFDataCreate, cfx_DataCreate), FX(CFDataGetBytePtr, cfx_DataGetBytePtr), FX(CFDataGetLength, cfx_DataGetLength),
    FX(CFDataCreateMutable, cfx_DataCreateMutable), FX(CFDataAppendBytes, cfx_DataAppendBytes),
    FX(CFDataGetMutableBytePtr, cfx_DataGetBytePtr),
    FX(CFNumberGetValue, cfx_NumberGetValue), FX(CFNumberGetType, cfx_NumberGetType),
    FX(CFNumberCreate, cfx_NumberCreate), FX(CFNumberIsFloatType, cfx_NumberIsFloatType),
    FX(CFNumberFormatterCreate, cfx_NumberFormatterCreate),
    FX(CFNumberFormatterCreateNumberFromString, cfx_NumberFormatterCreateNumberFromString),
    FX(CFRetain, cfx_Retain), FX(CFMakeCollectable, cfx_MakeCollectable), FX(CFShow, cfx_Show),
    FX(CFEqual, cfx_Equal), FX(CFHash, cfx_Hash), FX(CFCopyDescription, cfx_CopyDescription),
    FX(CFGetTypeID, cfx_GetTypeID), FX(CFStringGetTypeID, cfx_StringGetTypeID),
    FX(CFNumberGetTypeID, cfx_NumberGetTypeID), FX(CFDictionaryGetTypeID, cfx_DictionaryGetTypeID),
    FX(CFArrayGetTypeID, cfx_ArrayGetTypeID), FX(CFDataGetTypeID, cfx_DataGetTypeID),
    FX(CFBooleanGetTypeID, cfx_BooleanGetTypeID), FX(CFBooleanGetValue, cfx_BooleanGetValue),
    FX(CFArrayCreateMutableCopy, cfx_ArrayCreateMutableCopy), FX(CFArrayCreate, cfx_ArrayCreate),
    FX(CFArrayInsertValueAtIndex, cfx_ArrayInsertValueAtIndex),
    FX(CFArrayRemoveValueAtIndex, cfx_ArrayRemoveValueAtIndex), FX(CFArraySetValueAtIndex, cfx_ArraySetValueAtIndex),
    FX(CFArraySortValues, cfx_ArraySortValues), FX(CFRunLoopGetMain, cfx_RunLoopGetMain),
    FX(CFRunLoopAddSource, cfx_noop), FX(CFRunLoopRemoveSource, cfx_noop), FX(CFRunLoopWakeUp, cfx_noop),
    FX(CFUUIDCreate, cfx_UUIDCreate), FX(CFUUIDCreateString, cfx_UUIDCreateString),
    FX(NSLogv, f_NSLogv), FX(sel_registerName, f_sel_registerName), FX(sel_getUid, f_sel_registerName),
    FX(sel_getName, f_sel_getName), FX(NSSelectorFromString, f_NSSelectorFromString),
    FX(NSStringFromSelector, f_NSStringFromSelector), FX(NSStringFromClass, f_NSStringFromClass),
    FX(NSHomeDirectory, f_NSHomeDirectory), FX(NSTemporaryDirectory, f_NSTemporaryDirectory),
    FX(objc_sync_enter, f_objc_sync_enter), FX(objc_sync_exit, f_objc_sync_exit),
    FX(OSAtomicAdd32, f_OSAtomicAdd32), FX(OSAtomicAdd32Barrier, f_OSAtomicAdd32),
    FX(OSAtomicIncrement32, f_OSAtomicIncrement32), FX(OSAtomicIncrement32Barrier, f_OSAtomicIncrement32),
    FX(OSAtomicDecrement32, f_OSAtomicDecrement32), FX(OSAtomicDecrement32Barrier, f_OSAtomicDecrement32),
    FX(OSAtomicCompareAndSwap32, f_OSAtomicCompareAndSwap32),
    FX(OSAtomicCompareAndSwap32Barrier, f_OSAtomicCompareAndSwap32),
    FX(OSAtomicCompareAndSwapInt, f_OSAtomicCompareAndSwap32),
    FX(OSAtomicCompareAndSwapPtr, f_OSAtomicCompareAndSwapPtr),
    FX(OSAtomicCompareAndSwapPtrBarrier, f_OSAtomicCompareAndSwapPtr),
    FX(statfs, f_statfs),
    VX(NSFileSize, k_NSFileSize), VX(NSFileModificationDate, k_NSFileModificationDate), VX(NSFileType, k_NSFileType),
    VX(NSFileTypeDirectory, k_NSFileTypeDirectory), VX(NSFileTypeRegular, k_NSFileTypeRegular),
    VX(NSFileSystemSize, k_NSFileSystemSize), VX(NSFileSystemFreeSize, k_NSFileSystemFreeSize),
    VX(NSLocaleLanguageCode, k_NSLocaleLanguageCode), VX(NSLocaleCountryCode, k_NSLocaleCountryCode),
    VX(NSLocaleCurrencyCode, k_NSLocaleCurrencyCode), VX(NSLocaleCurrencySymbol, k_NSLocaleCurrencySymbol),
    VX(kCFLocaleLanguageCode, k_kCFLocaleLanguageCode),
    VX(NSDefaultRunLoopMode, k_NSDefaultRunLoopMode), VX(NSRunLoopCommonModes, k_NSRunLoopCommonModes),
    VX(NSGenericException, k_NSGenericException), VX(NSInternalInconsistencyException, k_NSInternalInconsistencyException),
    VX(NSInvalidArgumentException, k_NSInvalidArgumentException), VX(NSRangeException, k_NSRangeException),
    VX(NSLocalizedDescriptionKey, k_NSLocalizedDescriptionKey),
    VX(NSLocalizedFailureReasonErrorKey, k_NSLocalizedFailureReasonErrorKey),
    VX(NSUnderlyingErrorKey, k_NSUnderlyingErrorKey), VX(NSURLErrorDomain, k_NSURLErrorDomain),
    VX(NSCocoaErrorDomain, k_NSCocoaErrorDomain), VX(NSGregorianCalendar, k_NSGregorianCalendar),
    VX(kCFBundleVersionKey, k_kCFBundleVersionKey), VX(kCFBundleIdentifierKey, k_kCFBundleIdentifierKey),
    VX(kCFBundleNameKey, k_kCFBundleNameKey), VX(kEAGLColorFormatRGB565, k_kEAGLColorFormatRGB565),
    VX(UIApplicationDidBecomeActiveNotification, k_UIAppDidBecomeActive),
    VX(UIApplicationWillResignActiveNotification, k_UIAppWillResignActive),
    VX(UIApplicationDidEnterBackgroundNotification, k_UIAppDidEnterBackground),
    VX(UIApplicationWillEnterForegroundNotification, k_UIAppWillEnterForeground),
    VX(UIApplicationWillTerminateNotification, k_UIAppWillTerminate),
    VX(UIApplicationDidReceiveMemoryWarningNotification, k_UIAppDidReceiveMemoryWarning),
    VX(UIApplicationLaunchOptionsURLKey, k_UIAppLaunchURL),
    VX(UIApplicationLaunchOptionsRemoteNotificationKey, k_UIAppLaunchRemote),
    VX(UIDeviceOrientationDidChangeNotification, k_UIDeviceOrientationDidChange),
    VX(UIKeyboardWillShowNotification, k_UIKeyboardWillShow), VX(UIKeyboardWillHideNotification, k_UIKeyboardWillHide),
    VX(UIKeyboardDidShowNotification, k_UIKeyboardDidShow), VX(UIKeyboardBoundsUserInfoKey, k_UIKeyboardBounds),
    VX(UIKeyboardFrameEndUserInfoKey, k_UIKeyboardFrameEnd),
    VX(MPMovieDurationAvailableNotification, k_MPMovieDurationAvailable),
    VX(kCATransitionFade, k_kCATransitionFade), VX(kCATransitionPush, k_kCATransitionPush),
    VX(kCATransitionMoveIn, k_kCATransitionMoveIn), VX(kCATransitionReveal, k_kCATransitionReveal),
    VX(kCATransitionFromLeft, k_kCATransitionFromLeft), VX(kCATransitionFromRight, k_kCATransitionFromRight),
    VX(kCATransitionFromTop, k_kCATransitionFromTop), VX(kCATransitionFromBottom, k_kCATransitionFromBottom),
    VX(kCAMediaTimingFunctionEaseInEaseOut, k_kCAMediaTimingFunctionEaseInEaseOut),
    VX(kCAMediaTimingFunctionLinear, k_kCAMediaTimingFunctionLinear),
    VX(NSURLAuthenticationMethodServerTrust, k_NSURLAuthenticationMethodServerTrust),
    VX(kABPersonFirstNameProperty, k_kABPersonFirstName), VX(kABPersonLastNameProperty, k_kABPersonLastName),
    VX(kABPersonEmailProperty, k_kABPersonEmail), VX(kABPersonPhoneProperty, k_kABPersonPhone),
    VX(kCFBooleanTrue, k_kCFBooleanTrue), VX(kCFBooleanFalse, k_kCFBooleanFalse), VX(kCFNull, k_kCFNull),
    VX(kCFAllocatorNull, k_kCFAllocatorNull), VX(kCFAllocatorSystemDefault, k_kCFAllocatorSystemDefault),
    VX(kCFAllocatorMalloc, k_kCFAllocatorMalloc),
    AX(kCFTypeDictionaryKeyCallBacks, k_kCFTypeDictionaryKeyCallBacks),
    AX(kCFTypeDictionaryValueCallBacks, k_kCFTypeDictionaryValueCallBacks),
    AX(kCFTypeArrayCallBacks, k_kCFTypeArrayCallBacks),
    AX(kCFCopyStringDictionaryKeyCallBacks, k_kCFCopyStringDictionaryKeyCallBacks),
    VX(NSFoundationVersionNumber, k_NSFoundationVersionNumber),
    AX(CGPointZero, k_CGPointZero), AX(CGSizeZero, k_CGSizeZero), AX(CGRectZero, k_CGRectZero),
    AX(CGAffineTransformIdentity, k_CGAffineTransformIdentity),
};
#undef FX
#undef VX
#undef AX
const int foundation_ext_imports_count = sizeof(foundation_ext_imports) / sizeof(foundation_ext_imports[0]);
