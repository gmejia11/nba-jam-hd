/**
 * @file uikit.c
 * @brief UIKit / QuartzCore / EAGL / MediaPlayer / GameKit / StoreKit emulation and the app main loop.
 * @details UIApplicationMain() replicates what a typical MainWindow.nib does for an OpenGL game:
 *          app delegate (GAME_APP_DELEGATE) + UIWindow + GL view (GAME_GL_VIEW, initWithCoder:),
 *          outlets window/glView/delegate,
 *          then applicationDidFinishLaunching: and the run loop (touches, accelerometer, timers).
 *
 *          UIView instance layout must fit in 40 bytes: guest subclasses start their ivars at offset 41-44.
 */
#include <math.h>
#include <psp2/appmgr.h>
#include <psp2/common_dialog.h>
#include <psp2/ctrl.h>
#include <psp2/message_dialog.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/cpu.h>
#include <psp2/touch.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "gles.h"
#include "hle.h"
#include "input.h"
#include "log.h"
#include "macho.h"
#include "objc_rt.h"
#include "patch.h"

#define CLS(name) objc_getClass(name)
#ifdef GAME_LANDSCAPE_UI // iOS 8+: UIScreen bounds follow the interface orientation (landscape)
#define SCREEN_W 480.0f
#define SCREEN_H 320.0f
#else
#define SCREEN_W 320.0f
#define SCREEN_H 480.0f
#endif

typedef union {
    uint32_t u;
    float f;
} fbits;
static inline float F32(uint32_t u) { return ((fbits){.u = u}).f; }

static void o_void(id self, SEL s) {}
static uint32_t o_zero(id self, SEL s) { return 0; }
static uint32_t o_one(id self, SEL s) { return 1; }
static id o_self(id self, SEL s) { return self; }
static id o_self1(id self, SEL s, uint32_t a) { return self; }

// ---------------------------------------------------------------- UIView

typedef struct {
    objc_class *isa;      // 0
    float x, y, w, h;     // 4
    uint8_t hidden, opaque, interaction, multitouch; // 20
    id superview;         // 24
    id subviews;          // 28 (NSMutableArray)
    id layer;             // 32
    struct view_ext *ext; // 36
} ui_view;                // 40 bytes

struct view_ext {
    id bgcolor, text, font, textcolor;
    float alpha;
    int align, lines;
    int tag;
    id rootvc; // UIWindow.rootViewController
};

_Static_assert(sizeof(ui_view) == 40, "UIView host layout must be 40 bytes");

static struct view_ext *ext_of(ui_view *v) {
    if (!v->ext) {
        v->ext = calloc(1, sizeof(struct view_ext));
        v->ext->alpha = 1;
    }
    return v->ext;
}

static id v_initWithFrame(ui_view *v, SEL s, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    v->x = F32(x), v->y = F32(y), v->w = F32(w), v->h = F32(h);
    v->interaction = 1;
    v->opaque = 1;
    return v;
}
static id v_init(ui_view *v, SEL s) { return v_initWithFrame(v, s, 0, 0, 0, 0); }
static id v_initWithCoder(ui_view *v, SEL s, id coder) {
    v->x = 0, v->y = 0, v->w = SCREEN_W, v->h = SCREEN_H;
    v->interaction = 1;
    v->opaque = 1;
    return v;
}
static void v_frame(CGRect *r, ui_view *v, SEL s) { *r = (CGRect){v->x, v->y, v->w, v->h}; }
static void v_bounds(CGRect *r, ui_view *v, SEL s) { *r = (CGRect){0, 0, v->w, v->h}; }
static void v_center(CGPoint *r, ui_view *v, SEL s) { *r = (CGPoint){v->x + v->w / 2, v->y + v->h / 2}; }
static void v_setFrame(ui_view *v, SEL s, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    v->x = F32(x), v->y = F32(y), v->w = F32(w), v->h = F32(h);
}
static void v_setBounds(ui_view *v, SEL s, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    float cx = v->x + v->w / 2, cy = v->y + v->h / 2;
    v->w = F32(w), v->h = F32(h);
    v->x = cx - v->w / 2, v->y = cy - v->h / 2;
}
static void v_setCenter(ui_view *v, SEL s, uint32_t cx, uint32_t cy) {
    v->x = F32(cx) - v->w / 2;
    v->y = F32(cy) - v->h / 2;
}
static void v_addSubview(ui_view *v, SEL s, ui_view *sub) {
    if (!sub)
        return;
    if (!v->subviews)
        v->subviews = ns_array();
    if (sub->superview)
        msg(sub, "removeFromSuperview");
    ns_array_add(v->subviews, sub);
    sub->superview = v;
    l_debug("UIView: [%s addSubview:%s]", class_getName(object_getClass(v)), class_getName(object_getClass(sub)));
    if (object_respondsTo(sub, "didMoveToSuperview"))
        msg(sub, "didMoveToSuperview");
}
static void v_removeFromSuperview(ui_view *v, SEL s) {
    ui_view *p = v->superview;
    if (!p)
        return;
    uint32_t n = ns_array_count(p->subviews);
    id rest = ns_array();
    for (uint32_t i = 0; i < n; i++)
        if (ns_array_at(p->subviews, i) != v)
            ns_array_add(rest, ns_array_at(p->subviews, i));
    p->subviews = rest;
    v->superview = NULL;
}
static void v_bringSubviewToFront(ui_view *v, SEL s, ui_view *sub) {
    if (sub && sub->superview == v) {
        v_removeFromSuperview(sub, s);
        v_addSubview(v, s, sub);
    }
}
static id v_superview(ui_view *v, SEL s) { return v->superview; }
static id v_subviews(ui_view *v, SEL s) { return v->subviews ? v->subviews : ns_array(); }
static id v_window(ui_view *v, SEL s) {
    ui_view *p = v;
    while (p->superview)
        p = p->superview;
    return object_isKindOf(p, CLS("UIWindow")) ? p : NULL;
}
static void v_setHidden(ui_view *v, SEL s, int h) { v->hidden = h & 0xFF; }
static int v_isHidden(ui_view *v, SEL s) { return v->hidden; }
static void v_setOpaque(ui_view *v, SEL s, int o) { v->opaque = o & 0xFF; }
static void v_setUserInteractionEnabled(ui_view *v, SEL s, int e) { v->interaction = e & 0xFF; }
static int v_isUserInteractionEnabled(ui_view *v, SEL s) { return v->interaction; }
static void v_setMultipleTouchEnabled(ui_view *v, SEL s, int e) { v->multitouch = e & 0xFF; }
static void v_setBackgroundColor(ui_view *v, SEL s, id c) { ext_of(v)->bgcolor = c; }
static id v_backgroundColor(ui_view *v, SEL s) { return ext_of(v)->bgcolor; }
SOFTFP static void v_setAlpha(ui_view *v, SEL s, float a) { ext_of(v)->alpha = a; }
SOFTFP static float v_alpha(ui_view *v, SEL s) { return ext_of(v)->alpha; }
static void v_setTag(ui_view *v, SEL s, int t) { ext_of(v)->tag = t; }
static int v_tag(ui_view *v, SEL s) { return ext_of(v)->tag; }
static id v_layer(ui_view *v, SEL s) {
    if (!v->layer) {
        objc_class *lc = (objc_class *)msg((id)object_getClass(v), "layerClass");
        v->layer = (id)msg(class_createInstance(lc ? lc : CLS("CALayer")), "init");
        l_info("UIView: %s layer is %s", class_getName(object_getClass(v)), class_getName(object_getClass(v->layer)));
    }
    return v->layer;
}
static id v_layerClass(id c, SEL s) { return CLS("CALayer"); }
static void v_setTransform(ui_view *v, SEL s, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t tx, uint32_t ty) {}
// UIResponder default: pass the touches up the responder chain (superview), stopping at the window.
static void v_touches(ui_view *v, SEL s, id touches, id event) {
    ui_view *sup = (ui_view *)v->superview;
    if (sup && !object_isKindOf((id)sup, CLS("UIWindow")))
        msg2((id)sup, s, (uint32_t)touches, (uint32_t)event);
}

// The loader presents the game as a 1x screen (UIScreen scale = 1); config.txt "resolution" supersamples it.
SOFTFP static float v_contentScaleFactor(id self, SEL s) { return 1.0f; }

static const host_method uiview_i[] = {
    {"init", v_init}, {"initWithFrame:", v_initWithFrame}, {"initWithCoder:", v_initWithCoder},
    {"frame", v_frame}, {"bounds", v_bounds}, {"center", v_center}, {"setFrame:", v_setFrame},
    {"setBounds:", v_setBounds}, {"setCenter:", v_setCenter}, {"addSubview:", v_addSubview},
    {"removeFromSuperview", v_removeFromSuperview}, {"bringSubviewToFront:", v_bringSubviewToFront},
    {"superview", v_superview}, {"subviews", v_subviews}, {"window", v_window},
    {"setHidden:", v_setHidden}, {"isHidden", v_isHidden}, {"hidden", v_isHidden}, {"setOpaque:", v_setOpaque},
    {"setUserInteractionEnabled:", v_setUserInteractionEnabled},
    {"isUserInteractionEnabled", v_isUserInteractionEnabled},
    {"setMultipleTouchEnabled:", v_setMultipleTouchEnabled}, {"setExclusiveTouch:", o_self1},
    {"setBackgroundColor:", v_setBackgroundColor}, {"backgroundColor", v_backgroundColor},
    {"setAlpha:", v_setAlpha}, {"alpha", v_alpha}, {"setTag:", v_setTag}, {"tag", v_tag},
    {"layer", v_layer}, {"setTransform:", v_setTransform},
    {"setAutoresizingMask:", o_self1}, {"setAutoresizesSubviews:", o_self1}, {"setContentMode:", o_self1},
    {"setClipsToBounds:", o_self1}, {"setClearsContextBeforeDrawing:", o_self1},
    {"setContentScaleFactor:", o_self1}, {"contentScaleFactor", v_contentScaleFactor},
    {"setNeedsLayout", o_void}, {"setNeedsDisplay", o_void}, {"layoutSubviews", o_void},
    {"layoutIfNeeded", o_void}, {"sizeToFit", o_void}, {"didMoveToSuperview", o_void},
    {"touchesBegan:withEvent:", v_touches}, {"touchesMoved:withEvent:", v_touches},
    {"touchesEnded:withEvent:", v_touches}, {"touchesCancelled:withEvent:", v_touches},
    {NULL, NULL}};
static const host_method uiview_c[] = {{"layerClass", v_layerClass}, {NULL, NULL}};

static void window_became_key(ui_view *w);
static void w_makeKeyAndVisible(ui_view *v, SEL s) {
    v->hidden = 0;
    window_became_key(v);
}
static void w_makeKeyWindow(ui_view *v, SEL s) { window_became_key(v); }
static void window_root_changed(ui_view *w, id vc);
// rootViewController (apps without MainWindow.nib, iOS 4+): its view becomes the window's content
static void w_setRootViewController(ui_view *v, SEL s, id vc) {
    ext_of(v)->rootvc = vc;
    window_root_changed(v, vc);
}
static id w_rootViewController(ui_view *v, SEL s) { return ext_of(v)->rootvc; }
static const host_method uiwindow_i[] = {
    {"makeKeyAndVisible", w_makeKeyAndVisible}, {"makeKeyWindow", w_makeKeyWindow},
    {"setRootViewController:", w_setRootViewController}, {"rootViewController", w_rootViewController},
    {NULL, NULL}};

// UILabel: text is stored; on-screen drawing of UIKit labels over GL is not implemented yet.
static void lb_setText(ui_view *v, SEL s, id t) {
    ext_of(v)->text = t;
    l_debug("UILabel %p text: %s", v, ns_cstr(t));
}
static id lb_text(ui_view *v, SEL s) { return ext_of(v)->text; }
static void lb_setFont(ui_view *v, SEL s, id f) { ext_of(v)->font = f; }
static id lb_font(ui_view *v, SEL s) { return ext_of(v)->font; }
static void lb_setTextColor(ui_view *v, SEL s, id c) { ext_of(v)->textcolor = c; }
static void lb_setTextAlignment(ui_view *v, SEL s, int a) { ext_of(v)->align = a; }
static int lb_textAlignment(ui_view *v, SEL s) { return ext_of(v)->align; }
static void lb_setNumberOfLines(ui_view *v, SEL s, int n) { ext_of(v)->lines = n; }
static void lb_setShadowOffset(ui_view *v, SEL s, uint32_t w, uint32_t h) {}
static const host_method uilabel_i[] = {
    {"setText:", lb_setText}, {"text", lb_text}, {"setFont:", lb_setFont}, {"font", lb_font},
    {"setTextColor:", lb_setTextColor}, {"setShadowColor:", o_self1}, {"setShadowOffset:", lb_setShadowOffset},
    {"setTextAlignment:", lb_setTextAlignment}, {"textAlignment", lb_textAlignment},
    {"setNumberOfLines:", lb_setNumberOfLines}, {"setBaselineAdjustment:", o_self1},
    {"setAdjustsFontSizeToFitWidth:", o_self1}, {"setLineBreakMode:", o_self1}, {"baselineAdjustment", o_zero},
    {NULL, NULL}};

// UIActivityIndicatorView
static id ai_init(ui_view *v, SEL s, int style) { return v_initWithFrame(v, s, 0, 0, 0, 0); }
static void ai_start(ui_view *v, SEL s) { ext_of(v)->lines = 1; }
static void ai_stop(ui_view *v, SEL s) { ext_of(v)->lines = 0; }
static int ai_isAnimating(ui_view *v, SEL s) { return ext_of(v)->lines; }
static const host_method uiactivity_i[] = {
    {"initWithActivityIndicatorStyle:", ai_init}, {"startAnimating", ai_start}, {"stopAnimating", ai_stop},
    {"isAnimating", ai_isAnimating}, {"setHidesWhenStopped:", o_self1}, {NULL, NULL}};

// ---------------------------------------------------------------- UIViewController (instance size 132)

typedef struct {
    objc_class *isa;
    id view;
    id modal;
    id parent;
} ui_vc;

static id vc_init(ui_vc *vc, SEL s) { return vc; }
static id vc_initWithNib(ui_vc *vc, SEL s, id nib, id bundle) { return (id)msg(vc, "init"); }
static id vc_view(ui_vc *vc, SEL s) {
    if (!vc->view) {
        msg(vc, "loadView");
        if (!vc->view) {
            vc->view = (id)msg(class_createInstance(CLS("UIView")), "initWithCoder:");
        }
        msg(vc, "viewDidLoad");
    }
    return vc->view;
}
static void vc_setView(ui_vc *vc, SEL s, id v) { vc->view = v; }
static void vc_loadView(ui_vc *vc, SEL s) {}
static void vc_present(ui_vc *vc, SEL s, ui_vc *other, int animated) {
    l_info("UIViewController: present %s (modal views are not displayed)", class_getName(object_getClass(other)));
    vc->modal = other;
    if (other)
        other->parent = vc;
    if (other && object_isKindOf(other, CLS("MPMediaPickerController"))) {
        id delegate = ((id *)other)[4];
        if (delegate && object_respondsTo(delegate, "mediaPickerDidCancel:"))
            msg1(delegate, "mediaPickerDidCancel:", (uint32_t)other);
    }
}
static void vc_dismiss(ui_vc *vc, SEL s, int animated) { vc->modal = NULL; }
static id vc_parent(ui_vc *vc, SEL s) { return vc->parent; }
static const host_method uivc_i[] = {
    {"init", vc_init}, {"initWithNibName:bundle:", vc_initWithNib}, {"view", vc_view}, {"setView:", vc_setView},
    {"loadView", vc_loadView}, {"viewDidLoad", o_void}, {"viewWillAppear:", o_self1}, {"viewDidAppear:", o_self1},
    {"presentModalViewController:animated:", vc_present},
    {"dismissModalViewControllerAnimated:", vc_dismiss}, {"parentViewController", vc_parent},
    {"setWantsFullScreenLayout:", o_self1}, {"shouldAutorotateToInterfaceOrientation:", o_one},
    {NULL, NULL}};

// MPMediaPickerController {isa, view, modal, parent, delegate}
static id mp_initWithMediaTypes(id self, SEL s, int types) { return self; }
static void mp_setDelegate(id self, SEL s, id d) { ((id *)self)[4] = d; }
static const host_method mppicker_i[] = {
    {"initWithMediaTypes:", mp_initWithMediaTypes}, {"setDelegate:", mp_setDelegate},
    {"setAllowsPickingMultipleItems:", o_self1}, {"setPrompt:", o_self1}, {NULL, NULL}};

// ---------------------------------------------------------------- UIColor / UIFont

typedef struct {
    objc_class *isa;
    float r, g, b, a;
} ui_color;
static id color_new(float r, float g, float b, float a) {
    ui_color *c = (ui_color *)class_createInstance(CLS("UIColor"));
    c->r = r, c->g = g, c->b = b, c->a = a;
    return c;
}
static id c_black(id c, SEL s) { return color_new(0, 0, 0, 1); }
static id c_white(id c, SEL s) { return color_new(1, 1, 1, 1); }
static id c_clear(id c, SEL s) { return color_new(0, 0, 0, 0); }
SOFTFP static id c_rgba(id c, SEL s, float r, float g, float b, float a) { return color_new(r, g, b, a); }
SOFTFP static id c_initRGBA(ui_color *c, SEL s, float r, float g, float b, float a) {
    c->r = r, c->g = g, c->b = b, c->a = a;
    return c;
}
static id c_CGColor(id self, SEL s) { return self; }
static const host_method uicolor_i[] = {
    {"initWithRed:green:blue:alpha:", c_initRGBA}, {"CGColor", c_CGColor}, {"set", o_void}, {"setFill", o_void},
    {NULL, NULL}};
static const host_method uicolor_c[] = {
    {"blackColor", c_black}, {"whiteColor", c_white}, {"clearColor", c_clear},
    {"colorWithRed:green:blue:alpha:", c_rgba}, {NULL, NULL}};

typedef struct {
    objc_class *isa;
    float size;
    int bold;
} ui_font;
static id font_new(float size, int bold) {
    ui_font *f = (ui_font *)class_createInstance(CLS("UIFont"));
    f->size = size;
    f->bold = bold;
    return f;
}
SOFTFP static id f_system(id c, SEL s, float size) { return font_new(size, 0); }
SOFTFP static id f_bold(id c, SEL s, float size) { return font_new(size, 1); }
SOFTFP static id f_named(id c, SEL s, id name, float size) { return font_new(size, 0); }
SOFTFP static float f_pointSize(ui_font *f, SEL s) { return f->size; }
static const host_method uifont_i[] = {{"pointSize", f_pointSize}, {NULL, NULL}};
static const host_method uifont_c[] = {
    {"systemFontOfSize:", f_system}, {"boldSystemFontOfSize:", f_bold}, {"fontWithName:size:", f_named},
    {NULL, NULL}};

// ---------------------------------------------------------------- UIScreen / UIDevice / UIApplication

static id singleton(const char *cls) {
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

static id sc_main(id c, SEL s) { return singleton("UIScreen"); }
static void sc_bounds(CGRect *r, id self, SEL s) { *r = (CGRect){0, 0, SCREEN_W, SCREEN_H}; }
SOFTFP static float sc_scale(id self, SEL s) { return 1.0f; }
static const host_method uiscreen_i[] = {
    {"bounds", sc_bounds}, {"applicationFrame", sc_bounds}, {"scale", sc_scale}, {NULL, NULL}};
static const host_method uiscreen_c[] = {{"mainScreen", sc_main}, {NULL, NULL}};

static id dv_current(id c, SEL s) { return singleton("UIDevice"); }
static id dv_systemVersion(id self, SEL s) { return ns_str("4.2"); }
static id dv_model(id self, SEL s) { return ns_str("iPhone"); }
static id dv_name(id self, SEL s) { return ns_str("PS Vita"); }
static id dv_udid(id self, SEL s) { return ns_str("0000000000000000000000000000000000vita"); }
// UIDeviceOrientationLandscapeLeft (3) / Right (4) have the same values as UIInterfaceOrientationLandscapeRight (3) /
// Left (4) for the same physical position. Reporting portrait (1) made NBA JAM skip rotating touches.
int uikit_orientation(void);
static int dv_orientation(id self, SEL s) { return uikit_orientation(); }
static const host_method uidevice_i[] = {
    {"systemVersion", dv_systemVersion}, {"model", dv_model}, {"localizedModel", dv_model}, {"name", dv_name},
    {"systemName", dv_model}, {"uniqueIdentifier", dv_udid}, {"userInterfaceIdiom", o_zero},
    {"orientation", dv_orientation}, {"beginGeneratingDeviceOrientationNotifications", o_void},
    {"isMultitaskingSupported", o_zero}, {NULL, NULL}};
static const host_method uidevice_c[] = {{"currentDevice", dv_current}, {NULL, NULL}};

typedef struct {
    objc_class *isa;
    id delegate, keyWindow;
    int orientation;
} ui_app;
static int app_orientation = 3; // UIInterfaceOrientationLandscapeRight until the game says otherwise
// Orientation the game really draws in, when it differs from what it reports (NBA JAM reports LandscapeRight but its
// projection draws LandscapeLeft): set by patch.c, used for the presented image, touches and tilt.
static int forced_orientation;
void uikit_force_orientation(int o) { forced_orientation = o; }
int uikit_orientation(void) { return forced_orientation ? forced_orientation : app_orientation; }
static int dialog_open, menu_is_open;
// vglSwapBuffers(GL_TRUE) draws/updates the system dialog (not needed for the loader-drawn menu)
int ime_active(void) { return dialog_open && !menu_is_open; }

static id ap_shared(id c, SEL s) { return singleton("UIApplication"); }
static id ap_delegate(ui_app *a, SEL s) { return a->delegate; }
static void ap_setDelegate(ui_app *a, SEL s, id d) { a->delegate = d; }
static id ap_keyWindow(ui_app *a, SEL s) { return a->keyWindow; }
static void ap_setOrientation(ui_app *a, SEL s, int o, int animated) {
    l_info("UIApplication: statusBarOrientation = %d", o);
    a->orientation = o;
    if (o == 3 || o == 4)
        app_orientation = o;
}
static int ap_orientation(ui_app *a, SEL s) { return app_orientation; }
static int ap_openURL(ui_app *a, SEL s, id url) {
    l_info("UIApplication openURL: %s (ignored)", ns_cstr((id)msg(url, "absoluteString")));
    return 0;
}
static const host_method uiapp_i[] = {
    {"delegate", ap_delegate}, {"setDelegate:", ap_setDelegate}, {"keyWindow", ap_keyWindow},
    {"setIdleTimerDisabled:", o_self1}, {"setStatusBarOrientation:animated:", ap_setOrientation},
    {"setStatusBarOrientation:", ap_setOrientation}, {"statusBarOrientation", ap_orientation},
    {"setStatusBarHidden:animated:", o_self1}, {"setStatusBarHidden:", o_self1},
    {"setStatusBarHidden:withAnimation:", o_self1}, {"openURL:", ap_openURL}, {"canOpenURL:", o_zero},
    {"applicationState", o_zero}, {"beginIgnoringInteractionEvents", o_void},
    {"endIgnoringInteractionEvents", o_void}, {"setApplicationIconBadgeNumber:", o_self1}, {NULL, NULL}};
static const host_method uiapp_c[] = {{"sharedApplication", ap_shared}, {NULL, NULL}};

// ---------------------------------------------------------------- UIAlertView / UIActionSheet

typedef struct {
    objc_class *isa;
    id title, message, delegate;
    id buttons; // NSMutableArray of NSString
    int cancel;
    int visible;
} ui_alert;

static void alert_collect(ui_alert *a, id cancel, id first, va_list ap) {
    a->buttons = ns_array();
    a->cancel = -1;
    if (cancel) {
        a->cancel = 0;
        ns_array_add(a->buttons, cancel);
    }
    for (id b = first; b; b = va_arg(ap, id))
        ns_array_add(a->buttons, b);
}
static id al_init(ui_alert *a, SEL s, id title, id message, id delegate, id cancel, id first, ...) {
    a->title = title, a->message = message, a->delegate = delegate;
    va_list ap;
    va_start(ap, first);
    alert_collect(a, cancel, first, ap);
    va_end(ap);
    return a;
}
static void alert_click(ui_alert *a, int idx) {
    if (!a->visible)
        return;
    a->visible = 0;
    l_info("UIAlert/ActionSheet answered with button %d", idx);
    // Only the delegate methods of the dialog's own kind: the game's Dialog class implements both, and
    // actionSheet:didDismissWithButtonIndex: treats the LAST button as cancel -- calling it for an alert
    // turned "Yes" (index 1 of 2) into "No".
    const char *clicked = "alertView:clickedButtonAtIndex:", *dismissed = "alertView:didDismissWithButtonIndex:";
    if (object_isKindOf((id)a, CLS("UIActionSheet")))
        clicked = "actionSheet:clickedButtonAtIndex:", dismissed = "actionSheet:didDismissWithButtonIndex:";
    if (a->delegate && object_respondsTo(a->delegate, clicked))
        msg2(a->delegate, clicked, (uint32_t)a, idx);
    if (a->delegate && object_respondsTo(a->delegate, dismissed))
        msg2(a->delegate, dismissed, (uint32_t)a, idx);
}
// ---- system message dialog (sceMsgDialog) standing in for UIAlertView / UIActionSheet
#define MAX_ALERTS 8
static ui_alert *alert_queue[MAX_ALERTS];
static int nalerts;
static ui_alert *alert_shown;
static char dlg_text[512];
static SceMsgDialogButtonsParam dlg_buttons;
static int dlg_map[3]; // dialog button 1..3 -> UIKit button index

// ---- loader-drawn menu for alerts with more than 3 buttons (the 4-button pause menu: Resume / Options /
// Main Menu / Restart). sceMsgDialog fits only 3 buttons and takes all input on the console, so these are
// drawn by gles_present over the paused game and driven here with the D-pad / stick, Cross, Circle, START.
#define MENU_MAX 8
static ui_alert *menu_alert;
static const char *menu_labels[MENU_MAX];
static int menu_n, menu_sel;
static uint32_t menu_prev;

int uikit_menu(const char ***labels, int *n, int *sel) {
    if (!menu_alert)
        return 0;
    *labels = menu_labels, *n = menu_n, *sel = menu_sel;
    return 1;
}

static void menu_open(ui_alert *a) {
    menu_n = ns_array_count(a->buttons);
    if (menu_n > MENU_MAX)
        menu_n = MENU_MAX;
    for (int i = 0; i < menu_n; i++)
        menu_labels[i] = ns_cstr(ns_array_at(a->buttons, i));
    menu_sel = a->cancel >= 0 ? a->cancel : 0; // start on the cancel button (Resume in the pause menu)
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(0, &pad, 1);
    menu_prev = pad.buttons; // the button that opened the menu doesn't act on it
    menu_alert = a;
    alert_shown = a;
    dialog_open = 1, menu_is_open = 1;
    l_info("menu: %d options (loader-drawn)", menu_n);
}

static void menu_poll(void) {
    extern void gles_keepalive(void);
    gles_keepalive(); // the game stops presenting while paused
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(0, &pad, 1);
    uint32_t b = pad.buttons;
    if (pad.ly < 64)
        b |= SCE_CTRL_UP;
    else if (pad.ly > 192)
        b |= SCE_CTRL_DOWN;
    uint32_t pressed = b & ~menu_prev;
    menu_prev = b;
    if (pressed & SCE_CTRL_UP)
        menu_sel = (menu_sel + menu_n - 1) % menu_n;
    if (pressed & SCE_CTRL_DOWN)
        menu_sel = (menu_sel + 1) % menu_n;
    int pick = -1;
    if (pressed & SCE_CTRL_CROSS)
        pick = menu_sel;
    else if ((pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_START)) && menu_alert->cancel >= 0)
        pick = menu_alert->cancel;
    if (pick < 0)
        return;
    ui_alert *a = menu_alert;
    menu_alert = NULL;
    alert_shown = NULL;
    dialog_open = 0, menu_is_open = 0;
    alert_click(a, pick);
}

static void dialog_start(ui_alert *a) {
    if (ns_array_count(a->buttons) > 3) {
        menu_open(a);
        return;
    }
    int n = ns_array_count(a->buttons);
    const char *t = ns_cstr(a->title), *m = ns_cstr(a->message);
    // sceMsgDialog shows at most 3 buttons and, on the console, offers no way to cancel (the system dialog
    // takes all input). With more buttons (the 4-button pause menu: Resume(cancel) / Options / Main Menu /
    // Restart) we show the cancel button plus the last ones, so "Resume" stays reachable.
    int keep[3], nkeep = 0;
    if (n > 3) {
        if (a->cancel >= 0)
            keep[nkeep++] = a->cancel;
        for (int i = n - 1; i >= 0 && nkeep < 3; i--)
            if (i != a->cancel) {
                int pos = a->cancel >= 0 ? 1 : 0; // keep the original order after the cancel button
                memmove(&keep[pos + 1], &keep[pos], (nkeep - pos) * sizeof(int));
                keep[pos] = i;
                nkeep++;
            }
    }
    if (!*t && !*m) // the console's dialog doesn't like an empty message
        snprintf(dlg_text, sizeof(dlg_text), " ");
    else
        snprintf(dlg_text, sizeof(dlg_text), "%s%s%s", t, (*t && *m) ? "\n\n" : "", m);
    SceMsgDialogUserMessageParam um;
    memset(&um, 0, sizeof(um));
    memset(&dlg_buttons, 0, sizeof(dlg_buttons));
    um.msg = (const SceChar8 *)dlg_text;
    if (n == 2) {
        // two choices (e.g. "Quit race ... Are you sure?" No / Yes): the native Yes/No dialog, so no button is
        // shown twice. Yes = the non-cancel button, No = the cancel button (BUTTON_ID_YES = 1, NO = 2).
        um.buttonType = SCE_MSG_DIALOG_BUTTON_TYPE_YESNO;
        int no = a->cancel >= 0 ? a->cancel : 1, yes = no == 0 ? 1 : 0;
        dlg_map[0] = yes, dlg_map[1] = no, dlg_map[2] = no;
    } else if (n >= 2) {
        um.buttonType = SCE_MSG_DIALOG_BUTTON_TYPE_3BUTTONS;
        um.buttonParam = &dlg_buttons;
        const char **labels[3] = {&dlg_buttons.msg1, &dlg_buttons.msg2, &dlg_buttons.msg3};
        int k = 0;
        for (int j = 0; j < (nkeep ? nkeep : n) && k < 3; j++) {
            int i = nkeep ? keep[j] : j;
            *labels[k] = ns_cstr(ns_array_at(a->buttons, i));
            dlg_map[k++] = i;
        }
        for (; k < 3; k++) { // 2-button alerts: repeat the last button so every slot is valid
            *labels[k] = *labels[k - 1];
            dlg_map[k] = dlg_map[k - 1];
        }
    } else {
        um.buttonType = SCE_MSG_DIALOG_BUTTON_TYPE_OK;
        dlg_map[0] = dlg_map[1] = dlg_map[2] = 0;
    }
    SceMsgDialogParam p;
    sceMsgDialogParamInit(&p);
    p.mode = SCE_MSG_DIALOG_MODE_USER_MSG;
    p.userMsgParam = &um;
    int r = sceMsgDialogInit(&p);
    if (r < 0) {
        l_error("sceMsgDialogInit = 0x%08X: answering with button 0", r);
        alert_click(a, a->cancel >= 0 ? a->cancel : 0);
        return;
    }
    alert_shown = a;
    dialog_open = 1;
}

static void dialog_poll(void) {
    if (menu_alert) {
        menu_poll();
        return;
    }
    if (!alert_shown) {
        if (nalerts) {
            ui_alert *a = alert_queue[0];
            memmove(alert_queue, alert_queue + 1, --nalerts * sizeof(alert_queue[0]));
            dialog_start(a);
        }
        return;
    }
    SceCommonDialogStatus st = sceMsgDialogGetStatus();
    static int cancel_req, prev_buttons = -1;
    if (st == SCE_COMMON_DIALOG_STATUS_RUNNING) {
        // The console's 3-button dialog has no cancel: START / Circle close it as the alert's cancel button.
        SceCtrlData pad;
        sceCtrlPeekBufferPositive(0, &pad, 1);
        int pressed = pad.buttons & ~(prev_buttons < 0 ? pad.buttons : prev_buttons);
        prev_buttons = pad.buttons;
        if (alert_shown->cancel >= 0 && (pressed & (SCE_CTRL_START | SCE_CTRL_CIRCLE)) && !cancel_req) {
            cancel_req = 1;
            sceMsgDialogClose();
        }
        // On the console the common dialog only advances inside vglSwapBuffers(GL_TRUE); while paused the
        // game stops presenting, so re-present the last frame ourselves (Vita3K doesn't need this).
        extern void gles_keepalive(void);
        gles_keepalive();
        return;
    }
    SceMsgDialogResult res;
    memset(&res, 0, sizeof(res));
    sceMsgDialogGetResult(&res);
    sceMsgDialogTerm();
    ui_alert *a = alert_shown;
    alert_shown = NULL;
    dialog_open = 0;
    prev_buttons = -1;
    int idx;
    if (cancel_req) {
        cancel_req = 0;
        idx = a->cancel;
    } else if (res.buttonId >= SCE_MSG_DIALOG_BUTTON_ID_BUTTON1 && res.buttonId <= SCE_MSG_DIALOG_BUTTON_ID_BUTTON3)
        idx = dlg_map[res.buttonId - 1];
    else // closed with Circle/back: same as the cancel button
        idx = a->cancel >= 0 ? a->cancel : 0;
    alert_click(a, idx);
}

static void al_show(ui_alert *a, SEL s) {
    l_info("UIAlertView: \"%s\" - \"%s\" (%u buttons)", ns_cstr(a->title), ns_cstr(a->message),
           (unsigned)ns_array_count(a->buttons));
    a->visible = 1;
    if (a->delegate && object_respondsTo(a->delegate, "didPresentAlertView:"))
        msg1(a->delegate, "didPresentAlertView:", (uint32_t)a);
    if (nalerts < MAX_ALERTS)
        alert_queue[nalerts++] = a;
}
static void al_dismiss(ui_alert *a, SEL s, int idx, int animated) { a->visible = 0; }
static int al_numberOfButtons(ui_alert *a, SEL s) { return ns_array_count(a->buttons); }
static int al_cancelIndex(ui_alert *a, SEL s) { return a->cancel; }
static void al_setDelegate(ui_alert *a, SEL s, id d) { a->delegate = d; }
static id al_delegate(ui_alert *a, SEL s) { return a->delegate; }
static int al_isVisible(ui_alert *a, SEL s) { return a->visible; }
static id al_title(ui_alert *a, SEL s) { return a->title; }
static id al_buttonTitle(ui_alert *a, SEL s, int i) { return ns_array_at(a->buttons, i); }
static void al_setCancelIndex(ui_alert *a, SEL s, int i) { a->cancel = i; }
static int al_addButton(ui_alert *a, SEL s, id t) {
    if (!a->buttons)
        a->buttons = ns_array();
    ns_array_add(a->buttons, t);
    return ns_array_count(a->buttons) - 1;
}

// initWithTitle:delegate:cancelButtonTitle:destructiveButtonTitle:otherButtonTitles:
static id as_init(ui_alert *a, SEL s, id title, id delegate, id cancel, id destructive, id first, ...) {
    a->title = title, a->delegate = delegate;
    a->buttons = ns_array();
    if (destructive)
        ns_array_add(a->buttons, destructive);
    va_list ap;
    va_start(ap, first);
    for (id b = first; b; b = va_arg(ap, id))
        ns_array_add(a->buttons, b);
    va_end(ap);
    a->cancel = -1;
    if (cancel) {
        a->cancel = ns_array_count(a->buttons);
        ns_array_add(a->buttons, cancel);
    }
    return a;
}
static void as_showInView(ui_alert *a, SEL s, id view) {
    if (a->delegate && object_respondsTo(a->delegate, "didPresentActionSheet:"))
        msg1(a->delegate, "didPresentActionSheet:", (uint32_t)a);
    al_show(a, s);
}

static const host_method uialert_i[] = {
    {"initWithTitle:message:delegate:cancelButtonTitle:otherButtonTitles:", al_init}, {"show", al_show},
    {"dismissWithClickedButtonIndex:animated:", al_dismiss}, {"numberOfButtons", al_numberOfButtons},
    {"cancelButtonIndex", al_cancelIndex}, {"setDelegate:", al_setDelegate}, {"delegate", al_delegate},
    {"isVisible", al_isVisible}, {"title", al_title}, {"buttonTitleAtIndex:", al_buttonTitle},
    {"addButtonWithTitle:", al_addButton}, {"setTransform:", v_setTransform},
    {"setCancelButtonIndex:", al_setCancelIndex}, {NULL, NULL}};
static const host_method uiactionsheet_i[] = {
    {"initWithTitle:delegate:cancelButtonTitle:destructiveButtonTitle:otherButtonTitles:", as_init},
    {"showInView:", as_showInView}, {"setActionSheetStyle:", o_self1}, {NULL, NULL}};

// ---------------------------------------------------------------- UITouch / UIEvent / UIAccelerometer

typedef struct {
    objc_class *isa;
    float x, y, px, py;
    int phase, taps;
    id view;
    int vita_id;
    double timestamp;
} ui_touch;

static void t_location(CGPoint *r, ui_touch *t, SEL s, id view) { *r = (CGPoint){t->x, t->y}; }
static void t_prevLocation(CGPoint *r, ui_touch *t, SEL s, id view) { *r = (CGPoint){t->px, t->py}; }
static int t_phase(ui_touch *t, SEL s) { return t->phase; }
static int t_tapCount(ui_touch *t, SEL s) { return t->taps; }
static id t_view(ui_touch *t, SEL s) { return t->view; }
SOFTFP static double t_timestamp(ui_touch *t, SEL s) { return t->timestamp; }
static const host_method uitouch_i[] = {
    {"locationInView:", t_location}, {"previousLocationInView:", t_prevLocation}, {"phase", t_phase},
    {"tapCount", t_tapCount}, {"view", t_view}, {"timestamp", t_timestamp}, {NULL, NULL}};

typedef struct {
    objc_class *isa;
    id touches;
} ui_event;
static id ev_allTouches(ui_event *e, SEL s) { return e->touches; }
static id ev_touchesForView(ui_event *e, SEL s, id v) { return e->touches; }
static const host_method uievent_i[] = {
    {"allTouches", ev_allTouches}, {"touchesForView:", ev_touchesForView}, {NULL, NULL}};

typedef struct {
    objc_class *isa;
    id delegate;
    double interval;
    uint64_t next;
} ui_accel;
static id ac_shared(id c, SEL s) { return singleton("UIAccelerometer"); }
static void ac_setDelegate(ui_accel *a, SEL s, id d) {
    a->delegate = d;
    l_info("UIAccelerometer: delegate %s", class_getName(object_getClass(d)));
}
static id ac_delegate(ui_accel *a, SEL s) { return a->delegate; }
static void ac_setUpdateInterval(ui_accel *a, SEL s, uint32_t lo, uint32_t hi) {
    union { uint32_t w[2]; double d; } v = {{lo, hi}};
    a->interval = v.d;
}
static const host_method uiaccel_i[] = {
    {"setDelegate:", ac_setDelegate}, {"delegate", ac_delegate}, {"setUpdateInterval:", ac_setUpdateInterval},
    {NULL, NULL}};
static const host_method uiaccel_c[] = {{"sharedAccelerometer", ac_shared}, {NULL, NULL}};

typedef struct {
    objc_class *isa;
    double x, y, z, timestamp;
} ui_acceleration;
SOFTFP static double acn_x(ui_acceleration *a, SEL s) { return a->x; }
SOFTFP static double acn_y(ui_acceleration *a, SEL s) { return a->y; }
SOFTFP static double acn_z(ui_acceleration *a, SEL s) { return a->z; }
SOFTFP static double acn_t(ui_acceleration *a, SEL s) { return a->timestamp; }
static const host_method uiacceleration_i[] = {
    {"x", acn_x}, {"y", acn_y}, {"z", acn_z}, {"timestamp", acn_t}, {NULL, NULL}};

// ---------------------------------------------------------------- EAGL / CALayer

typedef struct {
    objc_class *isa;
    int api;
} eagl_ctx;
static id current_ctx;
static id ea_initWithAPI(eagl_ctx *c, SEL s, int api) {
    c->api = api;
    l_info("EAGLContext initWithAPI:%d", api);
    extern int gles_allow_es2, gles_api;
    if (api == 2 && gles_allow_es2) { // the game's GLSL renderer on vitaGL
        gles_api = 2;
        return (id)c;
    }
    return api == 1 ? (id)c : NULL; // GLES1 only
}
// The current context is per thread on iOS (a loader thread with a shared context must not change the main
// thread's); a secondary thread holding a context holds the GL token (gles.c).
static struct {
    SceUID tid;
    id ctx;
} thread_ctx[16];
static int ea_setCurrent(id cls, SEL s, id ctx) {
    extern SceUID uikit_main_tid(void);
    extern void gles_context_current(int has_ctx);
    SceUID me = sceKernelGetThreadId();
    if (me == uikit_main_tid()) {
        current_ctx = ctx;
        return 1;
    }
    int i, f = -1;
    for (i = 0; i < 16 && thread_ctx[i].tid != me; i++)
        if (!thread_ctx[i].tid && f < 0)
            f = i;
    if (i == 16 && f >= 0)
        i = f, thread_ctx[i].tid = me;
    if (i < 16) {
        thread_ctx[i].ctx = ctx;
        if (!ctx)
            thread_ctx[i].tid = 0;
    }
    gles_context_current(ctx != NULL);
    return 1;
}
static id ea_current(id cls, SEL s) {
    extern SceUID uikit_main_tid(void);
    SceUID me = sceKernelGetThreadId();
    if (me != uikit_main_tid())
        for (int i = 0; i < 16; i++)
            if (thread_ctx[i].tid == me)
                return thread_ctx[i].ctx;
    return me == uikit_main_tid() ? current_ctx : NULL;
}
static int ea_storage(id ctx, SEL s, int target, id drawable) {
    gles_drawable_storage();
    return 1;
}
static int ea_present(id ctx, SEL s, int target) {
    gles_present();
    return 1;
}
static int ea_api(eagl_ctx *c, SEL s) { return c->api; }
static const host_method eagl_i[] = {
    {"initWithAPI:", ea_initWithAPI}, {"initWithAPI:sharegroup:", ea_initWithAPI}, {"renderbufferStorage:fromDrawable:", ea_storage},
    {"presentRenderbuffer:", ea_present}, {"API", ea_api}, {NULL, NULL}};
static const host_method eagl_c[] = {
    {"setCurrentContext:", ea_setCurrent}, {"currentContext", ea_current}, {NULL, NULL}};

typedef struct {
    objc_class *isa;
    id props;
    int opaque;
} ca_layer;
static void la_setDrawableProperties(ca_layer *l, SEL s, id p) { l->props = p; }
static id la_drawableProperties(ca_layer *l, SEL s) { return l->props; }
static void la_setOpaque(ca_layer *l, SEL s, int o) { l->opaque = o; }
static void la_bounds(CGRect *r, id l, SEL s) { *r = (CGRect){0, 0, SCREEN_W, SCREEN_H}; }
static const host_method calayer_i[] = {
    {"setDrawableProperties:", la_setDrawableProperties}, {"drawableProperties", la_drawableProperties},
    {"setOpaque:", la_setOpaque}, {"bounds", la_bounds}, {"frame", la_bounds}, {"setContentsScale:", o_self1},
    {"setHidden:", o_self1}, {NULL, NULL}};

// ---------------------------------------------------------------- MediaPlayer (movies via movie.c, iPod music off)

typedef struct {
    objc_class *isa;
    id url;
    id view;
    int playing;
} mp_player;
extern int movie_start(const char *path), movie_poll(void), movie_active(void);
extern void movie_stop(void);
static mp_player *movie_owner; // controller whose movie is playing
static void defer_sel(id obj, const char *sel, double seconds) {
    uint32_t w[2];
    memcpy(w, &seconds, 8);
    msg4(obj, "performSelector:withObject:afterDelay:", (uint32_t)sel_intern(sel), 0, w[0], w[1]);
}
// iOS 3.x/4.x: the controller preloads by itself and posts ...PreloadDidFinish; the game then calls -play.
static id mpl_initWithURL(mp_player *p, SEL s, id url) {
    p->url = url;
    l_info("MPMoviePlayerController: %s", ns_cstr((id)msg(url, "path")));
    defer_sel(p, "__preload:", 0.1);
    return p;
}
static void mpl_preload_cb(id self, SEL s, id unused) {
    ns_post_notification("MPMoviePlayerContentPreloadDidFinishNotification", self);
}
static void mpl_finish_cb(id self, SEL s, id unused) {
    ns_post_notification("MPMoviePlayerPlaybackDidFinishNotification", self);
}
static void mpl_play(mp_player *p, SEL s) {
    id path = p->url ? (id)msg(p->url, "path") : NULL;
    if (path && movie_start(ns_cstr(path))) {
        p->playing = 1;
        movie_owner = p;
        return;
    }
    l_info("MPMoviePlayer: play %s (could not start: skipped)", ns_cstr(path));
    defer_sel(p, "__finish:", 0.1);
}
// iOS posts ...PlaybackDidFinish when a movie is stopped too.
static void mpl_stop(mp_player *p, SEL s) {
    if (!p->playing)
        return;
    p->playing = 0;
    if (movie_owner == p) {
        movie_stop();
        movie_owner = NULL;
    }
    defer_sel(p, "__finish:", 0.0);
}
// Run loop: advance the movie; when it ends (or is skipped with a button) tell the game.
static void movie_run(void) {
    if (!movie_owner)
        return;
    if (movie_poll()) {
        extern void gles_keepalive(void);
        gles_keepalive(); // present movie frames even if the game isn't presenting
        return;
    }
    mp_player *p = movie_owner;
    movie_owner = NULL;
    if (p->playing) {
        p->playing = 0;
        defer_sel(p, "__finish:", 0.0);
    }
}
static id mpl_view(mp_player *p, SEL s) {
    if (!p->view)
        p->view = (id)msg(class_createInstance(CLS("UIView")), "initWithCoder:");
    return p->view;
}
static id mpl_self(id self, SEL s) { return self; }
static id mpvc_init(id self, SEL s, id url) {
    ((id *)self)[5] = (id)msg1(class_createInstance(CLS("MPMoviePlayerController")), "initWithContentURL:", (uint32_t)url);
    return self;
}
static id mpvc_player(id self, SEL s) { return ((id *)self)[5]; }
static const host_method mpplayer_i[] = {
    {"initWithContentURL:", mpl_initWithURL}, {"play", mpl_play}, {"stop", mpl_stop}, {"pause", o_void},
    {"prepareToPlay", o_void}, {"view", mpl_view}, {"__finish:", mpl_finish_cb}, {"__preload:", mpl_preload_cb}, {"moviePlayer", mpl_self},
    {"setMovieControlMode:", o_self1}, {"setControlStyle:", o_self1}, {"setMovieSourceType:", o_self1},
    {"setScalingMode:", o_self1}, {"setFullscreen:", o_self1}, {"setShouldAutoplay:", o_self1},
    {"setInitialPlaybackTime:", o_self}, {"setBackgroundColor:", o_self1}, {NULL, NULL}};
static const host_method mpplayervc_i[] = {
    {"initWithContentURL:", mpvc_init}, {"moviePlayer", mpvc_player}, {NULL, NULL}};

static id mpm_app(id c, SEL s) { return singleton("MPMusicPlayerController"); }
static const host_method mpmusic_i[] = {
    {"setRepeatMode:", o_self1}, {"setShuffleMode:", o_self1}, {"setQueueWithItemCollection:", o_self1},
    {"play", o_void}, {"stop", o_void}, {"pause", o_void}, {"skipToBeginning", o_void},
    {"beginGeneratingPlaybackNotifications", o_void}, {"endGeneratingPlaybackNotifications", o_void},
    {"nowPlayingItem", o_zero}, {"playbackState", o_zero}, {"setVolume:", o_self1}, {NULL, NULL}};
static const host_method mpmusic_c[] = {
    {"applicationMusicPlayer", mpm_app}, {"iPodMusicPlayer", mpm_app}, {"systemMusicPlayer", mpm_app},
    {NULL, NULL}};

// ---------------------------------------------------------------- GameKit / StoreKit (offline)

static id gk_local(id c, SEL s) { return singleton("GKLocalPlayer"); }
static const host_method gklocal_i[] = {
    {"isAuthenticated", o_zero}, {"authenticateWithCompletionHandler:", o_self1}, {"playerID", o_zero},
    {"alias", o_zero}, {NULL, NULL}};
static const host_method gklocal_c[] = {{"localPlayer", gk_local}, {NULL, NULL}};
static const host_method gkscore_i[] = {
    {"initWithCategory:", o_self1}, {"setValue:", o_self1}, {"reportScoreWithCompletionHandler:", o_self1},
    {NULL, NULL}};

static id sk_queue(id c, SEL s) { return singleton("SKPaymentQueue"); }
static const host_method skqueue_i[] = {
    {"addTransactionObserver:", o_self1}, {"removeTransactionObserver:", o_self1},
    {"restoreCompletedTransactions", o_void}, {"addPayment:", o_self1}, {"finishTransaction:", o_self1},
    {"transactions", o_zero}, {NULL, NULL}};
static const host_method skqueue_c[] = {
    {"defaultQueue", sk_queue}, {"canMakePayments", o_zero}, {NULL, NULL}};
static const host_method skrequest_i[] = {
    {"initWithProductIdentifiers:", o_self1}, {"setDelegate:", o_self1}, {"start", o_void}, {"cancel", o_void},
    {NULL, NULL}};

#include "glkit.inc"

// ---------------------------------------------------------------- AVAudioSession (iOS 6+)
// Games ask the shared session to become active / set its category before starting OpenAL: a nil session made
// -setActive:error: return NO and the game stayed silent. Everything succeeds; no other audio is ever playing.
static id avs_shared(id c, SEL s) { return singleton("AVAudioSession"); }
static int avs_yes2(id self, SEL s, uint32_t a, uint32_t b) { return 1; }
static int avs_yes3(id self, SEL s, uint32_t a, uint32_t b, uint32_t c) { return 1; }
static id avs_category(id self, SEL s) { return ns_str("AVAudioSessionCategoryAmbient"); }
SOFTFP static float avs_volume(id self, SEL s) { return 1.0f; }
SOFTFP static double avs_rate(id self, SEL s) { return 48000.0; }
SOFTFP static double avs_buffer(id self, SEL s) { return 0.01; }
static const host_method avsession_i[] = {
    {"setCategory:error:", avs_yes2}, {"setCategory:withOptions:error:", avs_yes3},
    {"setCategory:mode:options:error:", avs_yes3}, {"setActive:error:", avs_yes2},
    {"setActive:withOptions:error:", avs_yes3}, {"setMode:error:", avs_yes2},
    {"setPreferredSampleRate:error:", avs_yes3}, {"setPreferredIOBufferDuration:error:", avs_yes3},
    {"category", avs_category}, {"isOtherAudioPlaying", o_zero}, {"otherAudioPlaying", o_zero},
    {"secondaryAudioShouldBeSilencedHint", o_zero}, {"outputVolume", avs_volume}, {"sampleRate", avs_rate},
    {"IOBufferDuration", avs_buffer}, {"inputAvailable", o_zero}, {"isInputAvailable", o_zero},
    {"setDelegate:", o_self1}, {NULL, NULL}};
static const host_method avsession_c[] = {{"sharedInstance", avs_shared}, {NULL, NULL}};

// ---------------------------------------------------------------- class table (parents first)

const host_class_def uikit_classes[] = {
    {"UIResponder", "NSObject", 4, NULL, NULL},
    {"UIView", "UIResponder", sizeof(ui_view), uiview_i, uiview_c},
    {"UIWindow", "UIView", sizeof(ui_view), uiwindow_i, NULL},
    {"UILabel", "UIView", sizeof(ui_view), uilabel_i, NULL},
    {"UIActivityIndicatorView", "UIView", sizeof(ui_view), uiactivity_i, NULL},
    {"UIAlertView", "NSObject", sizeof(ui_alert), uialert_i, NULL},
    {"UIActionSheet", "UIAlertView", sizeof(ui_alert), uiactionsheet_i, NULL},
    {"UIViewController", "UIResponder", 132, uivc_i, NULL},
    {"MPMediaPickerController", "UIViewController", 132, mppicker_i, NULL},
    {"MPMoviePlayerViewController", "UIViewController", 132, mpplayervc_i, NULL},
    {"GKLeaderboardViewController", "UIViewController", 212, NULL, NULL},
    {"GKAchievementViewController", "UIViewController", 212, NULL, NULL},
    {"UIColor", "NSObject", sizeof(ui_color), uicolor_i, uicolor_c},
    {"UIFont", "NSObject", sizeof(ui_font), uifont_i, uifont_c},
    {"UIScreen", "NSObject", 16, uiscreen_i, uiscreen_c},
    {"UIDevice", "NSObject", 16, uidevice_i, uidevice_c},
    {"UIApplication", "UIResponder", sizeof(ui_app), uiapp_i, uiapp_c},
    {"UITouch", "NSObject", sizeof(ui_touch), uitouch_i, NULL},
    {"UIEvent", "NSObject", sizeof(ui_event), uievent_i, NULL},
    {"UIAccelerometer", "NSObject", sizeof(ui_accel), uiaccel_i, uiaccel_c},
    {"UIAcceleration", "NSObject", sizeof(ui_acceleration), uiacceleration_i, NULL},
    {"EAGLContext", "NSObject", sizeof(eagl_ctx), eagl_i, eagl_c},
    {"GLKView", "UIView", sizeof(glk_view), glkview_i, NULL},
    {"GLKViewController", "UIViewController", sizeof(glk_vc), glkvc_i, NULL},
    {"CALayer", "NSObject", sizeof(ca_layer), calayer_i, NULL},
    {"CAEAGLLayer", "CALayer", sizeof(ca_layer), NULL, NULL},
    {"MPMoviePlayerController", "NSObject", sizeof(mp_player), mpplayer_i, NULL},
    {"MPMusicPlayerController", "NSObject", 16, mpmusic_i, mpmusic_c},
    {"GKLocalPlayer", "NSObject", 16, gklocal_i, gklocal_c},
    {"AVAudioSession", "NSObject", 16, avsession_i, avsession_c},
    {"GKScore", "NSObject", 16, gkscore_i, NULL},
    {"SKPaymentQueue", "NSObject", 16, skqueue_i, skqueue_c},
    {"SKProductsRequest", "NSObject", 16, skrequest_i, NULL},
    {NULL}};

// ---------------------------------------------------------------- input -> UIKit events

#define MAX_TOUCH 8
static ui_touch *active[MAX_TOUCH];
static id gl_view, app_window;

// Vita screen (960x544) -> landscape 480x320 viewport rect -> portrait UIKit coordinates.
static void landscape_to_portrait(float lx, float ly, float *px, float *py) {
    lx = lx < 0 ? 0 : lx > 479 ? 479 : lx;
    ly = ly < 0 ? 0 : ly > 319 ? 319 : ly;
#ifdef GAME_LANDSCAPE_UI
    *px = lx, *py = ly; // landscape UIKit coordinates
    return;
#endif
    if (uikit_orientation() == 4) { // landscape left (home button left)
        *px = ly;
        *py = SCREEN_H - lx;
    } else { // landscape right (home button right)
        *px = SCREEN_W - ly;
        *py = lx;
    }
}

static void map_touch(int vx, int vy, float *px, float *py) {
    extern int gles_dst_x(void), gles_dst_w(void);
    const float dst_w = (float)gles_dst_w(), dst_x = (float)gles_dst_x();
    landscape_to_portrait((vx - dst_x) * 480.0f / dst_w, vy * 320.0f / 544.0f, px, py);
}

// Deepest visible subview containing the point whose class implements touchesBegan:withEvent:
static id hit_test(ui_view *v, float x, float y) {
    if (!v || v->hidden || !v->interaction)
        return NULL;
    uint32_t n = ns_array_count(v->subviews);
    for (int i = (int)n - 1; i >= 0; i--) {
        ui_view *sv = ns_array_at(v->subviews, i);
        id hit = hit_test(sv, x - v->x, y - v->y);
        if (hit)
            return hit;
    }
    // UILabel / UIImageView / UIActivityIndicatorView have userInteractionEnabled = NO by default on iOS.
    if (object_isKindOf(v, CLS("UILabel")) || object_isKindOf(v, CLS("UIActivityIndicatorView")) ||
        (CLS("UIImageView") && object_isKindOf(v, CLS("UIImageView"))))
        return NULL;
    if (x >= v->x && y >= v->y && x < v->x + v->w && y < v->y + v->h && object_isKindOf(v, CLS("UIView")) &&
        !object_isKindOf(v, CLS("UIWindow")))
        return v;
    return NULL;
}

// The GL view touches go to when no subview takes them: the app delegate's current glView if it has one (NBA JAM
// replaces the view created for MainWindow.nib with its own BGEAGLView, which reads the touches), else ours.
static id touch_view(void) {
    ui_app *app = (ui_app *)singleton("UIApplication");
    id d = app ? app->delegate : NULL;
    static SEL glv;
    if (!glv)
        glv = sel_intern("glView");
    if (d && object_respondsTo(d, glv)) {
        id v = (id)msg(d, "glView");
        if (v)
            return v;
    }
    return gl_view;
}
static void dispatch_touches(const char *sel, ui_touch **list, int n) {
    if (!n)
        return;
    id target = list[0]->view ? list[0]->view : touch_view();
    l_debug("touch: %s -> %s (%p) at %.0f,%.0f id 0x%X (%d touches)", sel, class_getName(object_getClass(target)),
            target, list[0]->x, list[0]->y, list[0]->vita_id, n);
    ui_event *ev = (ui_event *)class_createInstance(CLS("UIEvent"));
    id set = ns_set_from((id *)list, n);
    ev->touches = set;
    msg2(target, sel, (uint32_t)set, (uint32_t)ev);
}

// Virtual cursor for touch-only games: the right stick moves a pointer (landscape 480x320 guest points), CROSS
// held = a finger at the pointer (tap / drag). Drawn by gles.c; hidden after 3 s without use.
static float cur_lx = 240, cur_ly = 160;
static uint64_t cur_last_use;
static int cur_down;
int uikit_cursor(float *vx, float *vy, int *pressed) {
    extern int gles_dst_x(void), gles_dst_w(void);
    if (dialog_open || !cur_last_use || sceKernelGetProcessTimeWide() - cur_last_use > 3000000)
        return 0;
    *vx = gles_dst_x() + cur_lx * gles_dst_w() / 480.0f;
    *vy = cur_ly * 544.0f / 320.0f;
    *pressed = cur_down;
    return 1;
}
static void cursor_update(const SceCtrlData *pad) {
    float dx = (pad->rx - 128) / 128.0f, dy = (pad->ry - 128) / 128.0f;
    if (fabsf(dx) < 0.2f)
        dx = 0;
    if (fabsf(dy) < 0.2f)
        dy = 0;
    uint64_t now = sceKernelGetProcessTimeWide();
    if (dx || dy) {
        float speed = 7.0f * (dx * dx + dy * dy > 0.8f ? 1.6f : 1.0f); // points per frame, faster at full tilt
        cur_lx += dx * fabsf(dx) * speed * 1.4f;
        cur_ly += dy * fabsf(dy) * speed;
        cur_lx = cur_lx < 0 ? 0 : cur_lx > 479 ? 479 : cur_lx;
        cur_ly = cur_ly < 0 ? 0 : cur_ly > 319 ? 319 : cur_ly;
        cur_last_use = now;
    }
    extern int focus_owns_cross(void);
    cur_down = (pad->buttons & SCE_CTRL_CROSS) != 0 && !focus_owns_cross();
    static uint32_t prev_buttons;
    static int prev_rx, prev_ry;
    if (pad->buttons != prev_buttons || abs(pad->rx - prev_rx) > 40 || abs(pad->ry - prev_ry) > 40) {
        l_debug("pad: buttons 0x%08X lx %d ly %d rx %d ry %d cursor %.0f,%.0f", (unsigned)pad->buttons, pad->lx,
                pad->ly, pad->rx, pad->ry, cur_lx, cur_ly);
        prev_buttons = pad->buttons, prev_rx = pad->rx, prev_ry = pad->ry;
    }
    if (cur_down)
        cur_last_use = now;
}


// D-pad menu focus for touch-only menus: gles.c reports the scissor boxes the game drew its UI with (one per
// button); the D-pad moves a highlighted frame between them and CROSS taps the highlighted one. The right-stick
// cursor still works: whichever was used last owns CROSS.
static float focus_r[4]; // landscape x, y, w, h
static int focus_set;
static uint64_t focus_last_use;
static int focus_visible_now;
static void portrait_rect_to_landscape(const float p[4], float l[4]) {
#ifdef GAME_LANDSCAPE_UI
    memcpy(l, p, 4 * sizeof(float));
    return;
#endif
    if (uikit_orientation() == 4) { // landscape left: lx = 480 - py, ly = px
        l[0] = SCREEN_H - (p[1] + p[3]), l[1] = p[0];
    } else { // landscape right: lx = py, ly = 320 - px
        l[0] = p[1], l[1] = SCREEN_W - (p[0] + p[2]);
    }
    l[2] = p[3], l[3] = p[2];
}
int focus_owns_cross(void) { return focus_visible_now && focus_last_use >= cur_last_use; }
int uikit_focus(float *x, float *y, float *w, float *h) {
    extern int gles_dst_x(void), gles_dst_w(void);
    if (dialog_open || !focus_visible_now || focus_last_use < cur_last_use)
        return 0;
    float sx = gles_dst_w() / 480.0f, sy = 544.0f / 320.0f;
    *x = gles_dst_x() + focus_r[0] * sx, *y = focus_r[1] * sy, *w = focus_r[2] * sx, *h = focus_r[3] * sy;
    return 1;
}
// returns 1 and the landscape point to touch while CROSS is held on the focus
static int focus_update(const SceCtrlData *pad, float *tx, float *ty) {
    extern int gles_ui_targets(float (*out)[4], int max);
    float pr[48][4], t[48][4];
    int n = gles_ui_targets(pr, 48);
    for (int i = 0; i < n; i++)
        portrait_rect_to_landscape(pr[i], t[i]);
    // follow the focused box (it may move a little); lost if the screen changed
    focus_visible_now = 0;
    if (focus_set) {
        float cx = focus_r[0] + focus_r[2] / 2, cy = focus_r[1] + focus_r[3] / 2, best = 1e9f;
        int bi = -1;
        for (int i = 0; i < n; i++) {
            float dx = t[i][0] + t[i][2] / 2 - cx, dy = t[i][1] + t[i][3] / 2 - cy, d = dx * dx + dy * dy;
            if (d < best)
                best = d, bi = i;
        }
        if (bi >= 0 && best < 10 * 10) {
            memcpy(focus_r, t[bi], sizeof(focus_r));
            focus_visible_now = 1;
        }
    }
    static uint32_t prev;
    uint32_t pressed = pad->buttons & ~prev;
    prev = pad->buttons;
    int dx = (pressed & SCE_CTRL_RIGHT ? 1 : 0) - (pressed & SCE_CTRL_LEFT ? 1 : 0);
    int dy = (pressed & SCE_CTRL_DOWN ? 1 : 0) - (pressed & SCE_CTRL_UP ? 1 : 0);
    if ((dx || dy) && n) {
        int bi = -1;
        if (!focus_visible_now || focus_last_use < cur_last_use) {
            // first press: the box nearest the top-left, skipping the top bar (logos, help, back) when possible
            float best = 1e9f;
            for (int pass = 0; pass < 2 && bi < 0; pass++)
                for (int i = 0; i < n; i++) {
                    if (!pass && t[i][1] < 24)
                        continue;
                    float d = t[i][1] * 2 + t[i][0];
                    if (d < best)
                        best = d, bi = i;
                }
        } else { // nearest box in the pressed direction (perpendicular offset weighs more)
            float cx = focus_r[0] + focus_r[2] / 2, cy = focus_r[1] + focus_r[3] / 2, best = 1e9f;
            for (int i = 0; i < n; i++) {
                float ox = t[i][0] + t[i][2] / 2 - cx, oy = t[i][1] + t[i][3] / 2 - cy;
                float along = ox * dx + oy * dy, across = fabsf(dx ? oy : ox);
                if (along < 4)
                    continue;
                float score = along + across * 2.5f;
                if (score < best)
                    best = score, bi = i;
            }
        }
        if (bi >= 0) {
            memcpy(focus_r, t[bi], sizeof(focus_r));
            focus_set = focus_visible_now = 1;
        }
        focus_last_use = sceKernelGetProcessTimeWide();
    }
    // TRIANGLE = back: the small box in the top-left corner (where the game's menus put their back arrow)
    if (pad->buttons & SCE_CTRL_TRIANGLE) {
        int bi = -1;
        float best = 1e9f;
        for (int i = 0; i < n; i++) {
            float cx = t[i][0] + t[i][2] / 2, cy = t[i][1] + t[i][3] / 2, corner = cy * 2 + cx;
            if (cx < 120 && cy < 60 && t[i][2] < 140 && corner < best)
                best = corner, bi = i;
        }
        if (bi >= 0) {
            *tx = t[bi][0] + t[bi][2] / 2, *ty = t[bi][1] + t[bi][3] / 2;
            return 1;
        }
    }
    if (focus_visible_now && focus_last_use >= cur_last_use && (pad->buttons & SCE_CTRL_CROSS)) {
        focus_last_use = sceKernelGetProcessTimeWide();
        *tx = focus_r[0] + focus_r[2] / 2, *ty = focus_r[1] + focus_r[3] / 2;
        return 1;
    }
    return 0;
}

// Debug: scripted taps from DATA_PATH "autotouch.txt", one "seconds x y" per line (game portrait points, seconds
// since the run loop started), each held for 0.15 s. Lets the same navigation be replayed without a person.
typedef struct {
    float t, x, y;
} auto_tap;
static auto_tap auto_taps[64];
static int n_auto_taps = -1;
static uint64_t runloop_start;
static int auto_touch(float *x, float *y) {
    if (n_auto_taps < 0) {
        n_auto_taps = 0;
        FILE *f = fopen(DATA_PATH "autotouch.txt", "r");
        if (f) {
            while (n_auto_taps < 64 && fscanf(f, "%f %f %f", &auto_taps[n_auto_taps].t, &auto_taps[n_auto_taps].x,
                                              &auto_taps[n_auto_taps].y) == 3)
                n_auto_taps++;
            fclose(f);
            l_info("autotouch: %d scripted taps", n_auto_taps);
        }
        runloop_start = sceKernelGetProcessTimeWide();
    }
    float now = (sceKernelGetProcessTimeWide() - runloop_start) / 1e6f;
    for (int i = 0; i < n_auto_taps; i++)
        if (now >= auto_taps[i].t && now < auto_taps[i].t + 0.15f) {
            *x = auto_taps[i].x, *y = auto_taps[i].y;
            return 1;
        }
    return 0;
}

// Debug: scripted pad from DATA_PATH "autopad.txt", one "from to buttons lx ly rx ry" per line (seconds since the
// run loop started, SCE_CTRL_* mask in hex, sticks 0-255): replaces the real pad while active.
typedef struct {
    float t0, t1;
    unsigned buttons;
    int lx, ly, rx, ry;
} auto_pad;
static auto_pad auto_pads[32];
static int n_auto_pads = -1;
static void auto_pad_apply(SceCtrlData *pad) {
    if (n_auto_pads < 0) {
        n_auto_pads = 0;
        FILE *f = fopen(DATA_PATH "autopad.txt", "r");
        if (f) {
            auto_pad *a = auto_pads;
            while (n_auto_pads < 32 && fscanf(f, "%f %f %x %d %d %d %d", &a->t0, &a->t1, &a->buttons, &a->lx, &a->ly,
                                              &a->rx, &a->ry) == 7)
                n_auto_pads++, a++;
            fclose(f);
            l_info("autopad: %d scripted pad states", n_auto_pads);
        }
    }
    if (!n_auto_pads || !runloop_start)
        return;
    float now = (sceKernelGetProcessTimeWide() - runloop_start) / 1e6f;
    for (int i = 0; i < n_auto_pads; i++)
        if (now >= auto_pads[i].t0 && now < auto_pads[i].t1) {
            pad->buttons = auto_pads[i].buttons;
            pad->lx = auto_pads[i].lx, pad->ly = auto_pads[i].ly, pad->rx = auto_pads[i].rx, pad->ry = auto_pads[i].ry;
        }
}

static void process_touches(void) {
    SceTouchData t;
    if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &t, 1) < 1)
        t.reportNum = 0;
    ui_touch *began[MAX_TOUCH], *moved[MAX_TOUCH], *ended[MAX_TOUCH];
    int nb = 0, nm = 0, ne = 0;
    int seen[MAX_TOUCH] = {0};
    double now = sceKernelGetProcessTimeWide() / 1e6;
    // Gather real touches and virtual (button) touches as {id, portrait x, y}.
    struct {
        int id;
        float x, y;
    } pts[MAX_TOUCH];
    int npts = 0;
    for (int r = 0; r < t.reportNum && npts < MAX_TOUCH; r++, npts++) {
        pts[npts].id = t.report[r].id;
        map_touch(t.report[r].x / 2, t.report[r].y / 2, &pts[npts].x, &pts[npts].y);
    }
    if (npts < MAX_TOUCH && auto_touch(&pts[npts].x, &pts[npts].y))
        pts[npts++].id = 0x2100;
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(0, &pad, 1);
    auto_pad_apply(&pad);
    // port-generated touches (virtual sticks driven by the pad, patch.c)
    if (!dialog_open) {
        patch_vtouch vt[MAX_TOUCH];
        int nv = patch_virtual_touches(&pad, vt, MAX_TOUCH - npts);
        for (int v = 0; v < nv && npts < MAX_TOUCH; v++, npts++) {
            pts[npts].id = 0x4000 + vt[v].id;
            landscape_to_portrait(vt[v].lx, vt[v].ly, &pts[npts].x, &pts[npts].y);
        }
    }
    // touch-only menus: physical buttons press fixed points (table in patch.c), plus the virtual cursor
    if (!dialog_open && patch_touch_buttons_active()) {
        cursor_update(&pad);
        float ftx, fty;
        if (focus_update(&pad, &ftx, &fty) && npts < MAX_TOUCH) {
            pts[npts].id = 0x2200;
            landscape_to_portrait(ftx, fty, &pts[npts].x, &pts[npts].y);
            npts++;
        }
        if (cur_down && npts < MAX_TOUCH) {
            pts[npts].id = 0x2000;
            landscape_to_portrait(cur_lx, cur_ly, &pts[npts].x, &pts[npts].y);
            npts++;
        }
        int sy = pad.ly < 64 ? -1 : pad.ly > 192 ? 1 : 0;
        for (int b = 0; b < patch_touch_buttons_count && npts < MAX_TOUCH; b++)
            if ((pad.buttons & patch_touch_buttons[b].buttons) ||
                (patch_touch_buttons[b].stick && sy == patch_touch_buttons[b].stick)) {
                pts[npts].id = 0x3000 + b;
                landscape_to_portrait(patch_touch_buttons[b].lx, patch_touch_buttons[b].ly, &pts[npts].x, &pts[npts].y);
                npts++;
            }
    }
    for (int r = 0; r < npts; r++) {
        float px = pts[r].x, py = pts[r].y;
        int slot = -1;
        for (int i = 0; i < MAX_TOUCH; i++)
            if (active[i] && active[i]->vita_id == pts[r].id)
                slot = i;
        if (slot < 0) {
            for (int i = 0; i < MAX_TOUCH && slot < 0; i++)
                if (!active[i])
                    slot = i;
            if (slot < 0)
                continue;
            ui_touch *tc = (ui_touch *)class_createInstance(CLS("UITouch"));
            tc->vita_id = pts[r].id;
            tc->x = tc->px = px, tc->y = tc->py = py;
            tc->phase = 0, tc->taps = 1, tc->timestamp = now;
            tc->view = hit_test(app_window, px, py);
            if (!tc->view || tc->view == gl_view)
                tc->view = touch_view();
            active[slot] = tc;
            began[nb++] = tc;
        } else {
            ui_touch *tc = active[slot];
            tc->px = tc->x, tc->py = tc->y;
            if (tc->x != px || tc->y != py) {
                tc->x = px, tc->y = py;
                tc->phase = 1, tc->timestamp = now;
                moved[nm++] = tc;
            } else
                tc->phase = 2; // stationary
        }
        seen[slot] = 1;
    }
    for (int i = 0; i < MAX_TOUCH; i++)
        if (active[i] && !seen[i]) {
            active[i]->phase = 3;
            active[i]->timestamp = now;
            ended[ne++] = active[i];
            active[i] = NULL;
        }
    dispatch_touches("touchesBegan:withEvent:", began, nb);
    dispatch_touches("touchesMoved:withEvent:", moved, nm);
    dispatch_touches("touchesEnded:withEvent:", ended, ne);
}

// Left stick X (and L/R triggers) emulate tilting the device for steering.
int uikit_accelerometer_off; // set by patch.c: the delegate never gets accelerometer:didAccelerate:
static void process_accelerometer(void) {
    ui_accel *a = singleton("UIAccelerometer");
    if (!a->delegate || uikit_accelerometer_off)
        return;
    uint64_t now = sceKernelGetProcessTimeWide();
    if (now < a->next)
        return;
    a->next = now + (uint64_t)((a->interval > 0.001 ? a->interval : 0.016) * 1e6);
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(0, &pad, 1);
    float sx = (pad.lx - 128) / 128.0f;
    if (fabsf(sx) < 0.12f)
        sx = 0;
    if (pad.buttons & SCE_CTRL_LEFT)
        sx = -1;
    if (pad.buttons & SCE_CTRL_RIGHT)
        sx = 1;
    float tilt = sx * 0.6f; // ~37 degrees at full lock
    // Pitch (tilting the top edge towards / away from you): either stick's vertical axis. Games read it as
    // atan2(z, x) (NBA Elite 11's free throws); centred = held reclined ~32 degrees, stick down = upright (0),
    // stick up = nearly flat (80: at exactly 90 atan2(z, x) jumps from -180 to +180 degrees and the game read the
    // motion backwards, so the free throw never released).
    float sy = (pad.ly - 128) / 128.0f, ry = (pad.ry - 128) / 128.0f;
    if (fabsf(ry) > fabsf(sy))
        sy = ry;
    if (fabsf(sy) < 0.12f)
        sy = 0;
    const float rest = 0.56f; // radians (~32 degrees)
    const float flat = 1.40f; // ~80 degrees
    float pitch = sy < 0 ? rest + (-sy) * (flat - rest) : rest - sy * rest;
    ui_acceleration *acc = (ui_acceleration *)class_createInstance(CLS("UIAcceleration"));
    // Device held landscape; steering = rotation around the screen normal. In portrait device axes the landscape
    // "horizontal" axis is Y, the landscape "vertical" one X.
    acc->x = -sinf(pitch) * cosf(tilt);
    acc->y = uikit_orientation() == 4 ? tilt : -tilt;
    acc->z = -cosf(pitch) * cosf(tilt);
    acc->timestamp = now / 1e6;
    patch_accelerometer(&acc->x, &acc->y, &acc->z);
    msg2(a->delegate, "accelerometer:didAccelerate:", (uint32_t)a, (uint32_t)acc);
}

void uikit_input_poll(void) {
    dialog_poll();
    if (dialog_open)
        return; // modal system dialog: the game gets no touches
    process_touches();
    process_accelerometer();
}

// ---------------------------------------------------------------- UIApplicationMain

// Stall watchdog: if no frame is presented for 3 s, log what the game was last doing.
extern volatile int gles_frames_presented;
extern void objc_trace_dump(void);
extern void audio_poll(void);

// PS button / sleep: the console freezes the process without warning, so on the way back we replay what iOS
// sends when an app goes to the background and returns, so the game pauses itself and resumes its sound
// (e.g. Ridge Racer Accelerated: Bridge::suspend -> GameMgr::setPause, Bridge::resume).
// Detected by the ON_RESUME system event (a time-gap heuristic would fire on race loading, which can take
// several seconds inside a single frame).
static void app_lifecycle_poll(id delegate, id app) {
    int resumed = 0;
    SceAppMgrSystemEvent ev;
    // bounded: on some setups (Vita3K) the call keeps reporting success, which hung the run loop forever
    for (int i = 0; i < 8 && sceAppMgrReceiveSystemEvent(&ev) >= 0; i++)
        if (ev.systemEvent == SCE_APPMGR_SYSTEMEVENT_ON_RESUME)
            resumed = 1;
    // A real suspend freezes the process, so a genuine ON_RESUME comes with a long gap since the previous
    // run-loop iteration. Vita3K keeps returning the same event: without these checks the game got
    // "resign active / become active" every frame and sat on its pause screen.
    // Edge-triggered: Vita3K reports ON_RESUME on every poll; a real resume reports it once, after a long gap.
    // (A level-triggered check fired during long loading frames and paused NBA Elite 11's match loading.)
    static uint64_t prev_iter, last_resume;
    static int prev_resumed = 1; // ignore an event already pending at startup
    uint64_t now = sceKernelGetProcessTimeWide(), gap = prev_iter ? now - prev_iter : 0;
    prev_iter = now;
    int fresh = resumed && !prev_resumed;
    prev_resumed = resumed;
    if (!fresh || !delegate || gap < 300000 || now - last_resume < 2000000)
        return;
    last_resume = now;
    l_info("app: resumed from the PS button / sleep -> applicationWillResignActive + applicationDidBecomeActive");
    if (object_respondsTo(delegate, "applicationWillResignActive:"))
        msg1(delegate, "applicationWillResignActive:", (uint32_t)app);
    if (object_respondsTo(delegate, "applicationDidBecomeActive:"))
        msg1(delegate, "applicationDidBecomeActive:", (uint32_t)app);
}
extern void patch_debug_state(void);
static int watchdog_thread(SceSize args, void *argp) {
    int last = -1, stalled = 0;
    for (;;) {
        sceKernelDelayThread(1000000);
        int f = gles_frames_presented;
        if (f == last) {
            if (++stalled == 3) {
                l_warn("STALL: no frame presented for 3 s (frame %d). Last ObjC messages:", f);
            {
                extern void gles_token_report(void);
                gles_token_report();
            }
                objc_trace_dump();
            }
            if (log_debug_mode && stalled % 3 == 0)
                patch_debug_state();
        } else
            stalled = 0;
        last = f;
    }
    return 0;
}

// GL view of apps that build their UI in code: the GAME_GL_VIEW instance (or the first view whose layer is a
// CAEAGLLayer subclass... approximated by the class name containing "GL") under the window.
static id find_gl_view(id v, int depth) {
    if (!v || depth > 6)
        return NULL;
    objc_class *want = objc_getClass(GAME_GL_VIEW);
    if ((want && object_isKindOf(v, want)) || strstr(class_getName(object_getClass(v)), "GLView"))
        return v;
    id subs = ((ui_view *)v)->subviews;
    int n = subs ? (int)msg(subs, "count") : 0;
    for (int i = 0; i < n; i++) {
        id r = find_gl_view((id)msg1(subs, "objectAtIndex:", i), depth + 1);
        if (r)
            return r;
    }
    return NULL;
}
static void window_root_changed(ui_view *w, id vc) {
    if (!vc)
        return;
    id view = (id)msg(vc, "view"); // loads it (loadView / viewDidLoad)
    if (view && !((ui_view *)view)->superview)
        msg1((id)w, "addSubview:", (uint32_t)view);
    if (view) {
        ((ui_view *)view)->x = ((ui_view *)view)->y = 0;
        ((ui_view *)view)->w = w->w, ((ui_view *)view)->h = w->h;
    }
    id glv = find_gl_view(view, 0);
    l_info("UIWindow: rootViewController %s, view %s, GL view %s", class_getName(object_getClass(vc)),
           view ? class_getName(object_getClass(view)) : "nil", glv ? class_getName(object_getClass(glv)) : "none");
    if (glv)
        gl_view = glv;
    if (object_respondsTo(vc, "viewWillAppear:"))
        msg1(vc, "viewWillAppear:", 0);
    if (object_respondsTo(vc, "viewDidAppear:"))
        msg1(vc, "viewDidAppear:", 0);
}
static void window_became_key(ui_view *w) {
    ui_app *app = (ui_app *)singleton("UIApplication");
    app_window = (id)w;
    if (app)
        app->keyWindow = (id)w;
}

static int ui_ApplicationMain(int argc, char **argv, id principal, id delegate_name) {
    SceUID wd = sceKernelCreateThread("stall_watchdog", watchdog_thread, 0x10000100, 0x4000, 0,
                                      cpu_light_mask(), NULL);
    if (wd >= 0)
        sceKernelStartThread(wd, 0, NULL);
    l_info("UIApplicationMain(principal=%s, delegate=%s)", ns_cstr(principal), ns_cstr(delegate_name));
    ui_app *app = (ui_app *)msg((id)CLS("UIApplication"), "sharedApplication");

    // --- MainWindow.nib equivalent
    objc_class *dc = objc_getClass(delegate_name ? ns_cstr(delegate_name) : GAME_APP_DELEGATE);
    if (!dc)
        dc = objc_getClass(GAME_APP_DELEGATE);
    if (!dc)
        fatal_error("app delegate class not found");
    id delegate = (id)msg(class_createInstance(dc), "init");
    id main_nib = (id)msg1((id)msg((id)CLS("NSBundle"), "mainBundle"), "objectForInfoDictionaryKey:",
                           (uint32_t)ns_str("NSMainNibFile"));
    if (!main_nib && object_respondsTo(delegate, "application:didFinishLaunchingWithOptions:")) {
        // No MainWindow.nib (iOS 4+ apps): the delegate creates the window and its rootViewController itself.
        app->delegate = delegate;
        l_info("-> application:didFinishLaunchingWithOptions: (no main nib)");
        msg2(delegate, "application:didFinishLaunchingWithOptions:", (uint32_t)app, 0);
        if (!gl_view && app_window)
            gl_view = find_gl_view(app_window, 0);
        l_info("GL view: %s", gl_view ? class_getName(object_getClass(gl_view)) : "none yet");
        if (gl_view)
            msg(gl_view, "layoutSubviews");
        if (object_respondsTo(delegate, "applicationDidBecomeActive:"))
            msg1(delegate, "applicationDidBecomeActive:", (uint32_t)app);
        goto run_loop;
    }
    app_window = (id)msg(class_createInstance(CLS("UIWindow")), "initWithCoder:");
    objc_class *vc = objc_getClass(GAME_GL_VIEW);
    gl_view = (id)msg1(class_createInstance(vc), "initWithCoder:", 0);
    if (!gl_view)
        fatal_error("-[EAGLView initWithCoder:] returned nil");
    msg1(app_window, "addSubview:", (uint32_t)gl_view);
    msg1(delegate, "setWindow:", (uint32_t)app_window);
    msg1(delegate, "setGlView:", (uint32_t)gl_view);
    app->delegate = delegate;
    app->keyWindow = app_window;

    l_info("-> applicationDidFinishLaunching:");
    msg1(delegate, "applicationDidFinishLaunching:", (uint32_t)app);
    l_info("-> layoutSubviews");
    msg(gl_view, "layoutSubviews");
    if (object_respondsTo(delegate, "applicationDidBecomeActive:"))
        msg1(delegate, "applicationDidBecomeActive:", (uint32_t)app);
run_loop:
    l_info("entering run loop");

    for (int iter = 0;; iter++) {
        int tr = iter < 2;
        if (tr) l_debug("runloop %d: lifecycle", iter);
        app_lifecycle_poll(delegate, app);
        if (tr) l_debug("runloop %d: movie", iter);
        movie_run();
        if (tr) l_debug("runloop %d: input", iter);
        uikit_input_poll();
        if (tr) l_debug("runloop %d: main queue", iter);
        foundation_run_main_queue();
        gcd_run_timers();
        gcd_run_main_queue();
        if (tr) l_debug("runloop %d: timers", iter);
        foundation_run_timers();
        if (tr) l_debug("runloop %d: audio", iter);
        audio_poll(); // AudioQueue callbacks on the main run loop, like iOS
        patch_frame();
        int glk_drew = glk_run_frame(); // GLKViewController apps (presenting waits for vblank)
        double wait = foundation_next_timer_delay();
        if (glk_active && !glk_drew) {
            double gw = glk_wait_us() / 1e6; // exactly until the next GLKit frame is due
            if (wait > gw)
                wait = gw;
        }
        if (wait > 0.0003 && !glk_drew) {
            extern int gles_yield_begin(void);
            extern void gles_yield_end(int);
            int g = gles_yield_begin();
            sceKernelDelayThread((SceUInt)(wait * 1e6 > 20000 ? 20000 : wait * 1e6));
            gles_yield_end(g);
        }
    }
    return 0;
}

// CGAffineTransformMakeRotation(float angle) -> 6-float struct via hidden pointer (r0), angle in r1.
SOFTFP static void cg_MakeRotation(float *t, float angle) {
    float c = cosf(angle), s = sinf(angle);
    t[0] = c, t[1] = s, t[2] = -s, t[3] = c, t[4] = 0, t[5] = 0;
}

#define F(name, fn) {"_" #name, (uintptr_t)(fn), 0}
const import_entry uikit_imports[] = {
    F(UIApplicationMain, ui_ApplicationMain), F(CGAffineTransformMakeRotation, cg_MakeRotation),
};
const int uikit_imports_count = sizeof(uikit_imports) / sizeof(uikit_imports[0]);
