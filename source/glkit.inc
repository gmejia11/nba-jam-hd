// GLKit (iOS 5+): GLKView and GLKViewController, included by uikit.c (uses its view / view controller layouts).
// GLKView owns its drawable: bindDrawable creates (once) a framebuffer whose color renderbuffer backs the screen
// (gles.c maps it to vitaGL's default framebuffer) and binds it. GLKViewController drives the frame from the
// UIKit run loop (glk_run_frame): -update / glkViewControllerUpdate:, then [view display] = setCurrentContext,
// bindDrawable, drawRect: / glkView:drawInRect:, present.

#ifdef GAME_LANDSCAPE_UI // drawable the game sees (gles.c FB_W x FB_H, scaled internally)
#define FB_W_REPORTED() 480
#define FB_H_REPORTED() 320
#else
#define FB_W_REPORTED() 320
#define FB_H_REPORTED() 480
#endif

typedef struct {
    ui_view base;          // 40
    id context, delegate;  // 40, 44
    uint32_t fb, color_rb, depth_rb; // 52
    int color_fmt, depth_fmt, stencil_fmt, multisample; // 68
    int set_needs_display; // 72
} glk_view;               // 76

typedef struct {
    ui_vc base;
    uint8_t uivc_rest[132 - sizeof(ui_vc)];
    id delegate;           // 132
    int fps, paused, pause_on_resign, resume_on_active; // 136
    uint32_t frames;       // 152
    uint64_t last_update, last_draw, first_resume, last_resume; // 160 (8-aligned)
} glk_vc;

static glk_vc *glk_active; // the controller being driven (the window's rootViewController, or the last one shown)

typedef void (*gl_fn_genv)(int, uint32_t *);
typedef void (*gl_fn_bind)(uint32_t, uint32_t);
typedef void (*gl_fn_storage)(uint32_t, uint32_t, int, int);
typedef void (*gl_fn_attach)(uint32_t, uint32_t, uint32_t, uint32_t);
static void *glk_gl(const char *name) {
    const import_entry *e = imports_lookup(name);
    if (!e)
        l_error("GLKit: %s missing", name);
    return e ? (void *)e->addr : NULL;
}

static id glkv_initWithFrame(glk_view *v, SEL s, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    v_initWithFrame(&v->base, s, x, y, w, h);
    v->color_fmt = 0; // GLKViewDrawableColorFormatRGBA8888
    v->set_needs_display = 1;
    return (id)v;
}
// initWithFrame:context: -> (self, _cmd, x, y, w, h, context): the context is the 7th word (on the stack)
static id glkv_initWithFrameContext(glk_view *v, SEL s, uint32_t x, uint32_t y, uint32_t w, uint32_t h, id ctx) {
    glkv_initWithFrame(v, s, x, y, w, h);
    v->context = ctx;
    return (id)v;
}
static id glkv_initWithCoder(glk_view *v, SEL s, id coder) {
    float fw = SCREEN_W, fh = SCREEN_H, z = 0;
    uint32_t w, h, zz;
    memcpy(&w, &fw, 4), memcpy(&h, &fh, 4), memcpy(&zz, &z, 4);
    return glkv_initWithFrame(v, s, zz, zz, w, h);
}
static void glkv_setContext(glk_view *v, SEL s, id c) { v->context = c; }
static id glkv_context(glk_view *v, SEL s) { return v->context; }
static void glkv_setDelegate(glk_view *v, SEL s, id d) { v->delegate = d; }
static id glkv_delegate(glk_view *v, SEL s) { return v->delegate; }
static void glkv_setColorFmt(glk_view *v, SEL s, int f) { v->color_fmt = f; }
static int glkv_colorFmt(glk_view *v, SEL s) { return v->color_fmt; }
static void glkv_setDepthFmt(glk_view *v, SEL s, int f) { v->depth_fmt = f; }
static int glkv_depthFmt(glk_view *v, SEL s) { return v->depth_fmt; }
static void glkv_setStencilFmt(glk_view *v, SEL s, int f) { v->stencil_fmt = f; }
static int glkv_stencilFmt(glk_view *v, SEL s) { return v->stencil_fmt; }
static void glkv_setMultisample(glk_view *v, SEL s, int f) { v->multisample = f; }
static int glkv_multisample(glk_view *v, SEL s) { return v->multisample; }
static void glkv_setEnableSND(glk_view *v, SEL s, int f) { v->set_needs_display = f; }
static int glkv_enableSND(glk_view *v, SEL s) { return v->set_needs_display; }
static int glkv_drawableWidth(glk_view *v, SEL s) { return FB_W_REPORTED(); }
static int glkv_drawableHeight(glk_view *v, SEL s) { return FB_H_REPORTED(); }

static void glkv_bindDrawable(glk_view *v, SEL s) {
    if (!v->fb) { // GLKView's own framebuffer, as on iOS (games read GL_FRAMEBUFFER_BINDING after this)
        ((gl_fn_genv)glk_gl("_glGenFramebuffers"))(1, &v->fb);
        ((gl_fn_genv)glk_gl("_glGenRenderbuffers"))(1, &v->color_rb);
        ((gl_fn_bind)glk_gl("_glBindFramebuffer"))(0x8D40 /* GL_FRAMEBUFFER */, v->fb);
        ((gl_fn_bind)glk_gl("_glBindRenderbuffer"))(0x8D41 /* GL_RENDERBUFFER */, v->color_rb);
        gles_drawable_storage(); // the bound renderbuffer backs the screen
        ((gl_fn_attach)glk_gl("_glFramebufferRenderbuffer"))(0x8D40, 0x8CE0 /* COLOR0 */, 0x8D41, v->color_rb);
        if (v->depth_fmt || v->stencil_fmt) {
            // GLKViewDrawableStencilFormat8: a packed depth+stencil buffer (stencil masks of the UI: without it the
            // team logos and the initials wheel were missing on the console - Vita3K's host GPU always has one)
            int st = v->stencil_fmt != 0;
            ((gl_fn_genv)glk_gl("_glGenRenderbuffers"))(1, &v->depth_rb);
            ((gl_fn_bind)glk_gl("_glBindRenderbuffer"))(0x8D41, v->depth_rb);
            ((gl_fn_storage)glk_gl("_glRenderbufferStorage"))(0x8D41, st ? 0x88F0 /* DEPTH24_STENCIL8 */
                                                                          : 0x81A6 /* DEPTH24 */,
                                                              FB_W_REPORTED(), FB_H_REPORTED());
            ((gl_fn_attach)glk_gl("_glFramebufferRenderbuffer"))(0x8D40, st ? 0x821A /* DEPTH_STENCIL */ : 0x8D00,
                                                                 0x8D41, v->depth_rb);
        }
        ((gl_fn_bind)glk_gl("_glBindRenderbuffer"))(0x8D41, v->color_rb);
        l_info("GLKView: drawable fb %u (color rb %u, depth rb %u, depth fmt %d, stencil fmt %d)", v->fb, v->color_rb,
               v->depth_rb, v->depth_fmt, v->stencil_fmt);
    }
    ((gl_fn_bind)glk_gl("_glBindFramebuffer"))(0x8D40, v->fb);
    typedef void (*vp_fn)(int, int, int, int);
    ((vp_fn)glk_gl("_glViewport"))(0, 0, FB_W_REPORTED(), FB_H_REPORTED());
}
static void glkv_deleteDrawable(glk_view *v, SEL s) {}

static void glkv_display(glk_view *v, SEL s) {
    if (v->context)
        msg1((id)CLS("EAGLContext"), "setCurrentContext:", (uint32_t)v->context);
    msg((id)v, "bindDrawable");
    float r[4] = {0, 0, v->base.w, v->base.h};
    uint32_t w[4];
    memcpy(w, r, 16);
    if (v->delegate && object_respondsTo(v->delegate, "glkView:drawInRect:"))
        call_guest6(objc_lookup(v->delegate, sel_intern("glkView:drawInRect:"), 0), (uint32_t)v->delegate,
                    (uint32_t)sel_intern("glkView:drawInRect:"), (uint32_t)v, w[0], w[1], w[2]); // h on the stack: unused
    else if (object_respondsTo((id)v, "drawRect:"))
        msg4((id)v, "drawRect:", w[0], w[1], w[2], w[3]);
    gles_present();
}
static id glkv_snapshot(glk_view *v, SEL s) { return NULL; }

static const host_method glkview_i[] = {
    {"initWithFrame:", glkv_initWithFrame}, {"initWithFrame:context:", glkv_initWithFrameContext},
    {"initWithCoder:", glkv_initWithCoder}, {"setContext:", glkv_setContext}, {"context", glkv_context},
    {"setDelegate:", glkv_setDelegate}, {"delegate", glkv_delegate},
    {"setDrawableColorFormat:", glkv_setColorFmt}, {"drawableColorFormat", glkv_colorFmt},
    {"setDrawableDepthFormat:", glkv_setDepthFmt}, {"drawableDepthFormat", glkv_depthFmt},
    {"setDrawableStencilFormat:", glkv_setStencilFmt}, {"drawableStencilFormat", glkv_stencilFmt},
    {"setDrawableMultisample:", glkv_setMultisample}, {"drawableMultisample", glkv_multisample},
    {"setEnableSetNeedsDisplay:", glkv_setEnableSND}, {"enableSetNeedsDisplay", glkv_enableSND},
    {"drawableWidth", glkv_drawableWidth}, {"drawableHeight", glkv_drawableHeight},
    {"bindDrawable", glkv_bindDrawable}, {"deleteDrawable", glkv_deleteDrawable}, {"display", glkv_display},
    {"snapshot", glkv_snapshot}, {NULL, NULL}};

// ---------------------------------------------------------------- GLKViewController
static id glkvc_init(glk_vc *c, SEL s) {
    c->fps = 30; // GLKViewController default
    c->pause_on_resign = c->resume_on_active = 1;
    return (id)c;
}
static id glkvc_initWithNib(glk_vc *c, SEL s, id nib, id bundle) { return glkvc_init(c, s); }
static id glkvc_initWithCoder(glk_vc *c, SEL s, id coder) { return glkvc_init(c, s); }
static void glkvc_loadView(glk_vc *c, SEL s) {
    // default view: a GLKView filling the screen (subclasses usually create their own in loadView)
    c->base.view = glkv_initWithCoder((glk_view *)class_createInstance(CLS("GLKView")), s, NULL);
}
static void glkvc_setDelegate(glk_vc *c, SEL s, id d) { c->delegate = d; }
static id glkvc_delegate(glk_vc *c, SEL s) { return c->delegate; }
static void glkvc_setFps(glk_vc *c, SEL s, int f) {
    c->fps = f;
    l_info("GLKViewController: preferredFramesPerSecond %d", f);
}
static int glkvc_fps(glk_vc *c, SEL s) { return c->fps; }
static int glkvc_framesPerSecond(glk_vc *c, SEL s) { return c->fps >= 60 ? 60 : c->fps > 30 ? 60 : 30; }
static void glkvc_setPaused(glk_vc *c, SEL s, int p) {
    if (c->paused && !p)
        c->last_resume = sceKernelGetProcessTimeWide();
    c->paused = p;
}
static int glkvc_paused(glk_vc *c, SEL s) { return c->paused; }
static uint32_t glkvc_frames(glk_vc *c, SEL s) { return c->frames; }
static void glkvc_setPauseOnResign(glk_vc *c, SEL s, int v) { c->pause_on_resign = v; }
static int glkvc_pauseOnResign(glk_vc *c, SEL s) { return c->pause_on_resign; }
static void glkvc_setResumeOnActive(glk_vc *c, SEL s, int v) { c->resume_on_active = v; }
static int glkvc_resumeOnActive(glk_vc *c, SEL s) { return c->resume_on_active; }
// NSTimeInterval (double) results: returned in r0:r1 (SOFTFP)
static double glk_since(uint64_t t) { return t ? (sceKernelGetProcessTimeWide() - t) / 1e6 : 0; }
static double glkvc_sinceUpdate(glk_vc *c, SEL s) { return glk_since(c->last_update); }
static double glkvc_sinceDraw(glk_vc *c, SEL s) { return glk_since(c->last_draw); }
static double glkvc_sinceFirstResume(glk_vc *c, SEL s) { return glk_since(c->first_resume); }
static double glkvc_sinceLastResume(glk_vc *c, SEL s) { return glk_since(c->last_resume); }
static void glkvc_viewDidAppear(glk_vc *c, SEL s, int animated) {
    if (!glk_active)
        l_info("GLKViewController: %s drives the frames", class_getName(object_getClass(c)));
    glk_active = c;
    if (!c->first_resume)
        c->first_resume = c->last_resume = sceKernelGetProcessTimeWide();
}

static const host_method glkvc_i[] = {
    {"init", glkvc_init}, {"initWithNibName:bundle:", glkvc_initWithNib}, {"initWithCoder:", glkvc_initWithCoder},
    {"loadView", glkvc_loadView}, {"setDelegate:", glkvc_setDelegate}, {"delegate", glkvc_delegate},
    {"setPreferredFramesPerSecond:", glkvc_setFps}, {"preferredFramesPerSecond", glkvc_fps},
    {"framesPerSecond", glkvc_framesPerSecond}, {"setPaused:", glkvc_setPaused}, {"isPaused", glkvc_paused},
    {"paused", glkvc_paused}, {"framesDisplayed", glkvc_frames},
    {"setPauseOnWillResignActive:", glkvc_setPauseOnResign}, {"pauseOnWillResignActive", glkvc_pauseOnResign},
    {"setResumeOnDidBecomeActive:", glkvc_setResumeOnActive}, {"resumeOnDidBecomeActive", glkvc_resumeOnActive},
    {"timeSinceLastUpdate", glkvc_sinceUpdate}, {"timeSinceLastDraw", glkvc_sinceDraw},
    {"timeSinceFirstResume", glkvc_sinceFirstResume}, {"timeSinceLastResume", glkvc_sinceLastResume},
    {"viewDidAppear:", glkvc_viewDidAppear}, {NULL, NULL}};

/** One GLKViewController frame (UIKit run loop). Returns 1 if a frame was drawn. */
// Frame pacing: each frame has a due time (previous due + period, no drift; reset when more than a frame late)
// and the run loop sleeps exactly until it (glk_wait_us). The old "period - 2 ms since the last draw" test with
// a 4 ms polling sleep delivered 60 fps games at ~17.6 ms per frame (~57 fps) even with CPU to spare.
static uint64_t glk_next_due;
static uint32_t glk_wait_us(void) {
    if (!glk_active || glk_active->paused || !glk_next_due)
        return 0;
    uint64_t now = sceKernelGetProcessTimeWide();
    return glk_next_due > now ? (uint32_t)(glk_next_due - now) : 0;
}
static int glk_run_frame(void) {
    glk_vc *c = glk_active;
    if (!c || c->paused)
        return 0;
    uint64_t now = sceKernelGetProcessTimeWide();
    int fps = glkvc_framesPerSecond(c, NULL);
    uint32_t period = 1000000u / fps;
    if (glk_next_due && now + 300 < glk_next_due)
        return 0;
    glk_next_due = glk_next_due && now < glk_next_due + period ? glk_next_due + period : now + period;
    int tr = c->frames < 3;
    if (tr)
        l_info("GLKit frame %u: update", (unsigned)c->frames);
    extern uint64_t prof_update_us, prof_display_us, prof_present_us;
    uint64_t pt = sceKernelGetProcessTimeWide();
    if (c->delegate && object_respondsTo(c->delegate, "glkViewControllerUpdate:"))
        msg1(c->delegate, "glkViewControllerUpdate:", (uint32_t)c);
    else if (object_respondsTo((id)c, "update"))
        msg((id)c, "update");
    prof_update_us += sceKernelGetProcessTimeWide() - pt;
    c->last_update = now;
    id v = (id)msg((id)c, "view");
    if (tr)
        l_info("GLKit frame %u: display %s", (unsigned)c->frames, v ? class_getName(object_getClass(v)) : "nil");
    pt = sceKernelGetProcessTimeWide();
    uint64_t present_before = prof_present_us;
    if (v)
        msg(v, "display");
    prof_display_us += sceKernelGetProcessTimeWide() - pt - (prof_present_us - present_before); // without present
    if (tr)
        l_info("GLKit frame %u: done", (unsigned)c->frames);
    c->last_draw = now;
    c->frames++;
    return 1;
}
