/**
 * @file objc_rt.h
 * @brief Minimal Objective-C 2.0 runtime (32-bit iOS ABI) shared by guest and host classes.
 * @details Guest classes (from __objc_classlist) and host classes (Foundation/UIKit emulated in C)
 *          use the same in-memory layout (class_t / class_ro_t / method_list_t), so a guest class can
 *          inherit from a host class (EAGLView : UIView) and a host method can be overridden by guest code.
 *
 *          Selectors are uniqued C strings (pointer comparison). Host IMPs are native functions wrapped in
 *          ml_align_call thunks, so they can be called from guest code with a 4-byte aligned stack.
 */
#pragma once
#include <stdint.h>

#include "imports.h"

typedef void *id;
typedef const char *SEL;

typedef struct method_t {
    SEL name;
    const char *types;
    void *imp;
} method_t;

typedef struct method_list_t {
    uint32_t entsize_flags;
    uint32_t count;
    method_t methods[];
} method_list_t;

typedef struct class_ro_t {
    uint32_t flags, instanceStart, instanceSize;
    const uint8_t *ivarLayout;
    const char *name;
    method_list_t *baseMethods;
    void *baseProtocols, *ivars;
    const uint8_t *weakIvarLayout;
    void *baseProperties;
} class_ro_t;

typedef struct objc_class {
    struct objc_class *isa, *superclass;
    void *cache, *vtable;
    uintptr_t data; // class_ro_t* (low 2 bits: flags)
} objc_class;

#define RO_META 0x1

typedef struct {
    float x, y;
} CGPoint;
typedef struct {
    float w, h;
} CGSize;
typedef struct {
    float x, y, w, h;
} CGRect;

/** Host method definition: selector name + native function (SOFTFP if it takes/returns floats). */
typedef struct {
    const char *sel;
    void *fn;
} host_method;

/** instance_size value marking a definition as a category (methods added to an existing class). */
#define HOST_CATEGORY 0xFFFFFFFFu

/** Host class definition. Methods tables are NULL-terminated ({NULL, NULL}). */
typedef struct {
    const char *name, *super;
    uint32_t instance_size;
    const host_method *imethods, *cmethods;
} host_class_def;

/** Registers a table of host classes (call before objc_rt_init_host). */
void objc_register_host_classes(const host_class_def *defs);

/** Builds the host class hierarchy. Must run BEFORE macho_load (imports bind to host classes). */
void objc_rt_init_host(void);

/** Registers guest classes and uniques guest selectors. Must run AFTER macho_load. */
void objc_rt_init_guest(uintptr_t classlist, uint32_t nclasses, uintptr_t selrefs, uint32_t nselrefs);
/** Merges guest categories (__objc_catlist) into their classes. Run after objc_rt_init_guest. */
void objc_rt_attach_categories(uintptr_t catlist, uint32_t ncats);

/** Resolves _OBJC_CLASS_$_X / _OBJC_METACLASS_$_X / CF class references for the Mach-O loader. */
const import_entry *objc_import_lookup(const char *name);

/** Uniqued selector for a name. */
SEL sel_intern(const char *name);

/** Class lookup by name (guest or host), NULL if none. */
objc_class *objc_getClass(const char *name);

/** IMP lookup (used by objc_msgSend in asm.S). Never returns NULL (falls back to a nil-returning IMP). */
void *objc_lookup(id self, SEL sel, uint32_t caller); // caller: guest return address (logging only)

/** Replaces a method of a guest class (after objc_rt_init_guest, e.g. in patch_init) with a host function
 *  (signature: ret fn(id self, SEL cmd, args...)). Returns the old IMP (guest-callable with call_guest), or NULL. */
void *objc_replace_method(const char *cls, const char *sel, int class_method, void *fn);

/** IMP lookup in a class (and its superclasses), NULL if not implemented. */
void *class_lookup(objc_class *cls, SEL sel);

/** Allocates a zeroed instance of cls. */
id class_createInstance(objc_class *cls);

objc_class *object_getClass(id obj);
const char *class_getName(objc_class *cls);
int object_isClass(id obj);
int object_isKindOf(id obj, objc_class *cls);
int object_respondsTo(id obj, SEL sel);

/** Host-side message send (up to 4 / 6 word arguments). */
uint32_t msg(id self, const char *sel);
uint32_t msg1(id self, const char *sel, uint32_t a);
uint32_t msg2(id self, const char *sel, uint32_t a, uint32_t b);
uint32_t msg4(id self, const char *sel, uint32_t a, uint32_t b, uint32_t c, uint32_t d);

/** Native-callable thunk for a host function (as used for imports), from macho.c. */
uintptr_t macho_native_thunk(void *fn);

// asm.S
void objc_msgSend(void);
void objc_msgSend_stret(void);
void objc_msgSendSuper2(void);
void objc_msgSendSuper2_stret(void);
void objc_nil_imp(void);

// ---------------------------------------------------------------- Foundation helpers (foundation.c)

/** NSString layout, identical to __cfstring constants: {isa, flags, cstr, len}. */
typedef struct {
    objc_class *isa;
    uint32_t flags;
    char *str;
    uint32_t len;
} ns_string;

id ns_str(const char *s);            // new NSString (heap, never freed)
const char *ns_cstr(id s);           // C string of an NSString (or "" for nil)
id ns_array(void);                   // new NSMutableArray
void ns_array_add(id arr, id obj);   // append
uint32_t ns_array_count(id arr);
id ns_array_at(id arr, uint32_t i);
id ns_set_from(id *objs, uint32_t n);
void ns_post_notification(const char *name, id object);
void foundation_run_timers(void);     // fires due NSTimers (main loop)
void gcd_run_main_queue(void);  // dispatch_async / dispatch_after on the main queue (gcd_blocks.c)
void gcd_run_timers(void);      // dispatch timer sources
int uikit_main_tid(void);
void foundation_run_main_queue(void); // runs dispatch_async(main) blocks and delayed performSelector
double foundation_next_timer_delay(void);

void foundation_init(void); // NSString constants (after objc_rt_init_host)

extern const host_class_def foundation_classes[];
extern const host_class_def uikit_classes[];
extern const host_class_def text_classes[];
extern const host_class_def cg_classes[];
