#define _GNU_SOURCE

#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <GL/glx.h>
#include <dlfcn.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "config.h"
#include "controls.h"


#include "graphics.h"
#include "screenshot.h"
#include "utils.h"

/*
 * This file does the bare minimum to get the game onto the screen:
 *
 *   1. Redirect the game's X11 window creation onto an SDL window, so we
 *      own the event loop and can drive it from the input thread.
 *   2. Let SDL create the GL context (it copes with GLVND / PRIME render
 *      offload); turn the game's classic glX{ChooseVisual,CreateContext,
 *      MakeCurrent,SwapBuffers} calls into thin wrappers over SDL's.
 *   3. Draw the game off-screen, optionally at a multiple of its fixed
 *      resolution and widened to another aspect ratio, and scale each frame
 *      to the window / fullscreen size from gaelco.ini, letterboxing to keep
 *      the aspect.
 *   4. Stub the two XFree86-VidMode gamma-ramp calls.
 *
 * There is deliberately NO emulation of NVIDIA-only GL extensions
 * (register combiners, vertex weighting, vertex programs, fences,
 * GLX_NV_vertex_array_range, occlusion queries, ...). Run the game on an
 * NVIDIA driver that provides them natively.
 */

SDL_Window *sdl_window = NULL;

/* A driver that implements the NV extensions itself (NVIDIA's) runs the games
 * natively: every emulated entry point passes straight through. Set
 * GAELCO_NV_EMULATION=1 to use the GLSL translation anyway. */
static int nv_native, vw_native;

static int has_ext(const char *ext, const char *name)
{
    size_t n = strlen(name);
    for (const char *p = ext; (p = strstr(p, name)); p += n)
        if ((p == ext || p[-1] == ' ') && (p[n] == ' ' || p[n] == '\0')) return 1;
    return 0;
}

static void nv_detect(void)
{
    const char *(*gs)(unsigned) = (const char *(*)(unsigned))dlsym(RTLD_NEXT, "glGetString");
    const char *ext = gs ? gs(0x1F03 /* GL_EXTENSIONS */) : NULL;
    const char *force = getenv("GAELCO_NV_EMULATION");
    nv_native = ext && !(force && *force && *force != '0') &&
                has_ext(ext, "GL_NV_register_combiners") && has_ext(ext, "GL_NV_register_combiners2") &&
                has_ext(ext, "GL_NV_vertex_program") && has_ext(ext, "GL_NV_vertex_program1_1");
    vw_native = nv_native && has_ext(ext, "GL_EXT_vertex_weighting");
    fprintf(stderr, "[graphics] NV extensions %s, vertex weighting %s\n",
            nv_native ? "native" : "emulated", vw_native ? "native" : "emulated");
}

static void fb_init(void);
static void fb_resize(void);
static int fb_present(void);
static void ws_next_frame(void);

SDL_GLContext sdl_gl_context = NULL;
Display *sdl_display = NULL;
Window sdl_x11_window = None;
int sdl_initialized = 0;
int creating_sdl = 0;

/* Real on-screen framebuffer size (window client area or fullscreen). */
int window_width = 640;
int window_height = 480;

/* Fixed resolution the game itself renders at - everything it draws is
 * scaled from this rectangle up to window_width x window_height. */
int render_width = 640;
int render_height = 480;

/* Placement of the scaled render rectangle inside the real framebuffer:
 * a pixel the game draws at (x, y) lands at
 *     (letterbox_x + x * letterbox_scale_x, letterbox_y + y * letterbox_scale_y)
 * letterbox_{x,y} are non-zero only when keeping aspect leaves bars. */
static int letterbox_x = 0;
static int letterbox_y = 0;
static int letterbox_w = 640;
static int letterbox_h = 480;
static double letterbox_scale_x = 1.0;
static double letterbox_scale_y = 1.0;
int graphics_scaling_active = 0;
int graphics_present_scale_active = 0;

/* Widescreen: game pixels added to each side of the frame, which the 3D view
 * widens into. Needs the off-screen frame. */
static int ws_off = 0, ws_unavailable = 0, ws_full = 1;

static void ws_compute(void)
{
    const gaelco_config_t *cfg = config_get();
    double aspect = cfg->aspect;
    int follow = !cfg->fullscreen && cfg->width <= 0 && cfg->height <= 0;

    if (aspect < 0.0)
        aspect = follow || window_height <= 0 ? 0.0 : (double)window_width / window_height;
    double width = render_height * aspect;
    /* round down, so the frame fills the screen's height */
    ws_off = ws_unavailable || width < render_width + 2 ? 0 : (int)((width - render_width) / 2.0 + 1e-6);
}

static int frame_width(void)
{
    return render_width + 2 * ws_off;
}

void graphics_recompute_letterbox(void)
{
    const gaelco_config_t *cfg = config_get();

    if (render_width < 1)
    {
        render_width = 1;
    }

    if (render_height < 1)
    {
        render_height = 1;
    }

    ws_compute();
    int fw = frame_width();

    /* "Follow the game" mode: no explicit window size, not fullscreen. The
     * window always tracks the game's render size and nothing is scaled.
     * Forced here (rather than derived from an SDL size read-back) so a
     * late/!spurious SDL resize event can't flip scaling back on - CTR's
     * multi-pass renderer does not survive the viewport/scissor remap. */
    if (!cfg->fullscreen && cfg->width <= 0 && cfg->height <= 0)
    {
        window_width = fw;
        window_height = render_height;
        letterbox_x = 0;
        letterbox_y = 0;
        letterbox_w = fw;
        letterbox_h = render_height;
        letterbox_scale_x = 1.0;
        letterbox_scale_y = 1.0;
        graphics_scaling_active = 0;

        fprintf(stderr,
            "[graphics] scale: window %dx%d = render (follow-game, 1:1)\n",
            window_width, window_height);
        return;
    }

    if (!cfg->stretch)
    {
        double s = (double)window_width / fw;
        double sy = (double)window_height / render_height;

        if (sy < s)
        {
            s = sy;
        }

        if (cfg->integer_scale && s >= 1.0)
        {
            s = (double)(int)s;
        }

        if (s <= 0.0)
        {
            s = 1.0;
        }

        letterbox_scale_x = s;
        letterbox_scale_y = s;
        letterbox_w = (int)(fw * s + 0.5);
        letterbox_h = (int)(render_height * s + 0.5);
    }
    else
    {
        letterbox_scale_x = (double)window_width / fw;
        letterbox_scale_y = (double)window_height / render_height;
        letterbox_w = window_width;
        letterbox_h = window_height;
    }

    letterbox_x = (window_width - letterbox_w) / 2;
    letterbox_y = (window_height - letterbox_h) / 2;

    if (letterbox_x < 0)
    {
        letterbox_x = 0;
    }

    if (letterbox_y < 0)
    {
        letterbox_y = 0;
    }

    /* The games render their whole frame (including render-to-texture passes
     * that are copied back by pixel coordinate) at their native size, so any
     * per-viewport scaling desynchronises those copies and blacks the scene
     * out. Instead render everything 1:1 and scale only the finished frame to
     * the window at swap time (graphics_present_scale). */
    graphics_present_scale_active =
        letterbox_x != 0 || letterbox_y != 0 ||
        letterbox_w != fw || letterbox_h != render_height;
    graphics_scaling_active = 0;

    fprintf(stderr,
        "[graphics] scale: window %dx%d, render %dx%d -> rect %d,%d %dx%d (x%.3f%s)\n",
        window_width, window_height, render_width, render_height,
        letterbox_x, letterbox_y, letterbox_w, letterbox_h, letterbox_scale_x,
        graphics_scaling_active ? "" : ", 1:1");
}

void graphics_map_point(int x, int y, int *out_x, int *out_y)
{
    if (out_x)
    {
        *out_x = letterbox_x + (int)((x + ws_off) * letterbox_scale_x + 0.5);
    }

    if (out_y)
    {
        *out_y = letterbox_y + (int)(y * letterbox_scale_y + 0.5);
    }
}

void graphics_content_rect(int *x, int *y, int *w, int *h)
{
    if (x) *x = letterbox_x;
    if (y) *y = letterbox_y;
    if (w) *w = letterbox_w;
    if (h) *h = letterbox_h;
}

/* Re-read the real drawable size from SDL and rebuild the letterbox. */
void graphics_sync_window_size(void)
{
    if (!sdl_window)
    {
        return;
    }

    int w = 0;
    int h = 0;

    SDL_GL_GetDrawableSize(sdl_window, &w, &h);

    if (w <= 0 || h <= 0)
    {
        SDL_GetWindowSize(sdl_window, &w, &h);
    }

    if (w > 0 && h > 0)
    {
        window_width = w;
        window_height = h;
    }

    graphics_recompute_letterbox();
}

void graphics_toggle_fullscreen(void)
{
    if (!sdl_window)
    {
        return;
    }

    Uint32 flags = SDL_GetWindowFlags(sdl_window);
    int now_fs = (flags & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;

    SDL_SetWindowFullscreen(sdl_window,
        now_fs ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
    SDL_ShowCursor(now_fs ? SDL_ENABLE : SDL_DISABLE);

    if (now_fs)
    {
        const gaelco_config_t *cfg = config_get();
        SDL_SetWindowSize(sdl_window, cfg->width, cfg->height);
        SDL_SetWindowPosition(sdl_window,
            SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }

    graphics_sync_window_size();
}

int graphics_init_window(int width, int height)
{
    SDL_SysWMinfo wm;

    if (sdl_window != NULL)
    {
        return 1;
    }

    if (creating_sdl)
    {
        return 0;
    }

    creating_sdl = 1;

    config_load();

    const gaelco_config_t *cfg = config_get();

    /* The game passes the size it wants to render at (640x480 for Tokyo
     * Cop). Keep that as the internal render size; the real window size
     * comes from gaelco.ini instead. */
    if (width > 0)
    {
        render_width = width;
    }
    else
    {
        render_width = cfg->render_width;
    }

    if (height > 0)
    {
        render_height = height;
    }
    else
    {
        render_height = cfg->render_height;
    }

    Uint32 window_flags = SDL_WINDOW_SHOWN | SDL_WINDOW_OPENGL;

    if (cfg->fullscreen)
    {
        window_flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    }

    /* width/height == 0 in the config means "match the game's render size",
     * which keeps the letterbox scaler disabled (1:1). Only an explicit
     * gaelco.ini override or fullscreen turns scaling on. */
    window_width = cfg->width > 0 ? cfg->width : render_width;
    window_height = cfg->height > 0 ? cfg->height : render_height;

    debug("[graphics] creating SDL window %dx%d%s (render %dx%d)\n",
        window_width, window_height,
        cfg->fullscreen ? " fullscreen" : "",
        render_width, render_height);

    SDL_setenv("SDL_VIDEODRIVER", "x11", 1);

    if (!sdl_initialized)
    {
        if (SDL_Init(SDL_INIT_VIDEO) != 0)
        {
            debug("[graphics] SDL_Init failed: %s\n",
                SDL_GetError());
            creating_sdl = 0;
            return 0;
        }

        sdl_initialized = 1;
    }

    /* SDL_WINDOW_FULLSCREEN_DESKTOP alone is unreliable under Wayland
     * compositors (Xwayland), which can leave the window at its requested
     * size. Create it at the real desktop resolution so it fills the screen
     * and the scaler targets the right size. */
    if (cfg->fullscreen)
    {
        SDL_DisplayMode dm;
        if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0)
        {
            window_width = dm.w;
            window_height = dm.h;
        }
    }

    /* Leave the profile unset (legacy / no-profile context) - the games
     * are fixed-function + NV extensions. Just ask for the buffer sizes
     * they request in their own glXChooseVisual attrib lists. */
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    /* A destination alpha channel is required: the games capture the frame into
     * a texture (glCopyTexSubImage2D) and composite it back blended by its
     * alpha. Without an alpha buffer that alpha reads as 1.0, so the captured
     * image is fully opaque and paints black over the rendered scene. */
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    /* Championship Tuning Race casts stencil shadow volumes. */
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

    sdl_window = SDL_CreateWindow(
        getGameName(),
        SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED,
        window_width,
        window_height,
        window_flags);

    if (!sdl_window)
    {
        debug("[graphics] SDL_CreateWindow failed: %s\n",
            SDL_GetError());
        creating_sdl = 0;
        return 0;
    }

    if (cfg->fullscreen)
    {
        SDL_ShowCursor(SDL_DISABLE);
    }

    graphics_sync_window_size();

    memset(&wm, 0, sizeof(wm));
    SDL_VERSION(&wm.version);

    if (!SDL_GetWindowWMInfo(sdl_window, &wm))
    {
        debug("[graphics] SDL_GetWindowWMInfo failed: %s\n",
            SDL_GetError());
        SDL_DestroyWindow(sdl_window);
        sdl_window = NULL;
        creating_sdl = 0;
        return 0;
    }

    if (wm.subsystem != SDL_SYSWM_X11)
    {
        debug("[graphics] SDL window is not using X11 (subsystem=%d)\n",
            wm.subsystem);
        SDL_DestroyWindow(sdl_window);
        sdl_window = NULL;
        creating_sdl = 0;
        return 0;
    }

    sdl_display = wm.info.x11.display;
    sdl_x11_window = wm.info.x11.window;

    debug("[graphics] SDL X11 display = %p\n",
        (void *)sdl_display);
    debug("[graphics] SDL X11 window  = 0x%lx\n",
        (unsigned long)sdl_x11_window);

    /* Create the GL context now, while SDL still has all the context it
     * needs to pick the right vendor / FBConfig. The game's own
     * glXCreateContext / glXMakeCurrent become wrappers over this. */
    sdl_gl_context = SDL_GL_CreateContext(sdl_window);

    if (!sdl_gl_context)
    {
        fprintf(stderr, "[graphics] SDL_GL_CreateContext failed: %s\n", SDL_GetError());
    }
    else
    {
        SDL_GL_MakeCurrent(sdl_window, sdl_gl_context);
        nv_detect();
        fprintf(stderr, "[graphics] SDL GL context ready\n");

        fb_init();
    }

    creating_sdl = 0;
    return 1;
}

void graphics_show_window(void)
{
    if (sdl_window)
    {
        SDL_ShowWindow(sdl_window);
    }
}

void graphics_shutdown(void)
{
    if (sdl_gl_context)
    {
        SDL_GL_DeleteContext(sdl_gl_context);
        sdl_gl_context = NULL;
    }

    if (sdl_window)
    {
        SDL_DestroyWindow(sdl_window);
        sdl_window = NULL;
    }

    if (sdl_initialized)
    {
        SDL_Quit();
        sdl_initialized = 0;
    }
}

Display *graphics_get_display(void)
{
    return sdl_display;
}

Window graphics_get_window(void)
{
    return sdl_x11_window;
}

int graphics_is_sdl_window(Window window)
{
    return sdl_window != NULL && sdl_x11_window != 0 && window == sdl_x11_window;
}

/* ===================================================================== *
 *  X11 window-creation redirection                                       *
 * ===================================================================== */

typedef Display *(*real_XOpenDisplay_t)(const char *);
typedef Window (*real_XCreateWindow_t)(Display *, Window, int, int, unsigned int, unsigned int, unsigned int, int, unsigned int, Visual *, unsigned long, XSetWindowAttributes *);
typedef int (*real_XMapWindow_t)(Display *, Window);
typedef Bool (*XIfEventPredicate)(Display *, XEvent *, XPointer);
typedef int (*real_XIfEvent_t)(Display *, XEvent *, XIfEventPredicate, XPointer);

static real_XIfEvent_t real_XIfEvent_func = NULL;
static __thread XIfEventPredicate current_predicate = NULL;
static __thread XPointer current_predicate_arg = NULL;

static Bool proxy_x_if_event_predicate(Display *display, XEvent *event, XPointer arg)
{
    XIfEventPredicate predicate = current_predicate;
    XPointer predicate_arg = current_predicate_arg;

    if (!predicate)
    {
        return False;
    }

    return predicate(display, event, predicate_arg);
}

Display *XOpenDisplay(const char *display_name)
{
    static real_XOpenDisplay_t real_XOpenDisplay = NULL;

    if (!real_XOpenDisplay)
    {
        real_XOpenDisplay = (real_XOpenDisplay_t)dlsym(RTLD_NEXT, "XOpenDisplay");
    }

    if (creating_sdl)
    {
        if (real_XOpenDisplay)
        {
            return real_XOpenDisplay(display_name);
        }

        debug("[graphics] real XOpenDisplay unavailable\n");
        return NULL;
    }

    if (!sdl_window)
    {
        if (!graphics_init_window(window_width, window_height))
        {
            debug("[graphics] unable to initialize SDL window\n");
            return NULL;
        }

        controls_start_input_thread();
    }

    /* the game gets its own connection: box32 only translates the Display
     * structs it opened itself, and the game reads its fields directly */
    Display *display = real_XOpenDisplay ? real_XOpenDisplay(display_name) : NULL;

    debug("[graphics] XOpenDisplay(\"%s\") -> %p (SDL Display %p)\n",
        display_name ? display_name : "(null)",
        (void *)display, (void *)sdl_display);

    return display ? display : sdl_display;
}

Window XCreateWindow(Display *display, Window parent, int x, int y, unsigned int width, unsigned int height, unsigned int border_width, int depth, unsigned int class, Visual *visual, unsigned long valueMask, XSetWindowAttributes *attributes)
{
    static real_XCreateWindow_t real_XCreateWindow = NULL;

    if (!real_XCreateWindow)
    {
        real_XCreateWindow = (real_XCreateWindow_t)dlsym(RTLD_NEXT, "XCreateWindow");
    }

    if (creating_sdl)
    {
        if (real_XCreateWindow)
        {
            return real_XCreateWindow(display, parent, x, y, width, height, border_width, depth, class, visual, valueMask, attributes);
        }

        debug("[graphics] real XCreateWindow unavailable\n");
        return None;
    }

    if (!sdl_window)
    {
        /* Pass the game's requested size through as the *render* size;
         * graphics_init_window sizes the real window from gaelco.ini. */
        if (!graphics_init_window((int)width, (int)height))
        {
            debug("[graphics] XCreateWindow: SDL window creation failed\n");
            return None;
        }

        controls_start_input_thread();
    }

    debug("[graphics] XCreateWindow intercepted: requested %ux%u, SDL window 0x%lx\n",
        width, height, (unsigned long)sdl_x11_window);

    /* The game reveals its true render size here (it may differ from the
     * size the window was first created at - e.g. Championship Tuning Race
     * asks for 720x540). Adopt it as the render size. */
    if (width > 0 && height > 0 &&
        ((int)width != render_width || (int)height != render_height))
    {
        render_width = (int)width;
        render_height = (int)height;

        /* If the user did not pin a window size in gaelco.ini, keep the
         * real window matched to the render size so the letterbox scaler
         * stays disabled (1:1) - some engines (CTR) render multiple passes
         * / render-to-texture and don't survive the viewport+scissor
         * remap. An explicit override or fullscreen still scales. */
        const gaelco_config_t *cfg = config_get();

        if (cfg->width <= 0 && cfg->height <= 0 && !cfg->fullscreen && sdl_window)
        {
            /* Physically resize the drawable to the render size, then pump
             * events until SDL reports it (bounded wait) so the very first
             * frame already has a correctly-sized framebuffer. */
            ws_compute();
            SDL_SetWindowSize(sdl_window, frame_width(), render_height);

            for (int i = 0; i < 100; i++)
            {
                int dw = 0, dh = 0;
                SDL_PumpEvents();
                SDL_GL_GetDrawableSize(sdl_window, &dw, &dh);

                if (dw == frame_width() && dh == render_height)
                {
                    break;
                }

                SDL_Delay(2);
            }
        }

        graphics_recompute_letterbox();
        fb_resize();
    }

    return sdl_x11_window;
}

int XMapWindow(Display *display, Window window)
{
    static real_XMapWindow_t real_XMapWindow = NULL;

    if (!real_XMapWindow)
    {
        real_XMapWindow = (real_XMapWindow_t)dlsym(RTLD_NEXT, "XMapWindow");
    }

    if (graphics_is_sdl_window(window))
    {
        debug("[graphics] XMapWindow(0x%lx) -> SDL_ShowWindow()\n",
            (unsigned long)window);
        graphics_show_window();
        return 0;
    }

    if (real_XMapWindow)
    {
        return real_XMapWindow(display, window);
    }

    return 0;
}

int XIfEvent(Display *display, XEvent *event_return, XIfEventPredicate predicate, XPointer arg)
{
    if (!real_XIfEvent_func)
    {
        real_XIfEvent_func = (real_XIfEvent_t)dlsym(RTLD_NEXT, "XIfEvent");
    }

    /* The game blocks in XIfEvent waiting for a MapNotify on the window it
     * thinks it created. That window is really our SDL window, which SDL
     * has already mapped, so synthesise the MapNotify and return. */
    if (((uintptr_t)predicate == 0x080cd388 || (uintptr_t)predicate == 0x80d7190) && graphics_is_sdl_window((Window)(uintptr_t)arg))
    {
        debug("[graphics] XIfEvent: synthesizing MapNotify for window 0x%lx\n",
            (unsigned long)sdl_x11_window);

        if (event_return)
        {
            memset(event_return, 0, sizeof(XEvent));
            event_return->type = MapNotify;
            event_return->xmap.display = display;
            event_return->xmap.event = sdl_x11_window;
            event_return->xmap.window = sdl_x11_window;
            event_return->xmap.override_redirect = False;
        }

        return 1;
    }

    if (!real_XIfEvent_func)
    {
        debug("[graphics] XIfEvent: real XIfEvent unavailable\n");
        return 0;
    }

    current_predicate = predicate;
    current_predicate_arg = arg;

    int result = real_XIfEvent_func(display, event_return, proxy_x_if_event_predicate, arg);

    current_predicate = NULL;
    current_predicate_arg = NULL;

    return result;
}

/* ===================================================================== *
 *  GLX -> SDL GL context                                                 *
 *                                                                       *
 *  The game uses the classic GLX 1.2 API (glXChooseVisual +             *
 *  glXCreateContext + glXMakeCurrent + glXSwapBuffers). That path is    *
 *  broken under GLVND / PRIME render offload - glXChooseVisual returns  *
 *  NULL on the server's screen and glXCreateContext(NULL) is BadValue.  *
 *  SDL already made a working context in graphics_init_window(); route  *
 *  the game's calls straight to it.                                     *
 * ===================================================================== */

/* Caller XFree()s the result, matching glXChooseVisual semantics. Only
 * used so the game has a non-NULL XVisualInfo to hand around; the actual
 * context is SDL's regardless of what visual is in here. */
XVisualInfo *glXChooseVisual(Display *dpy, int screen, int *attribList)
{
    (void)attribList;

    XVisualInfo tmpl;
    memset(&tmpl, 0, sizeof(tmpl));
    tmpl.screen = screen;

    if (dpy && sdl_x11_window)
    {
        XWindowAttributes wa;

        if (XGetWindowAttributes(dpy, sdl_x11_window, &wa) && wa.visual)
        {
            tmpl.visualid = XVisualIDFromVisual(wa.visual);

            int n = 0;
            XVisualInfo *vi = XGetVisualInfo(dpy, VisualIDMask, &tmpl, &n);

            if (vi && n > 0)
            {
                debug("[graphics] glXChooseVisual -> SDL window visual 0x%lx\n",
                    (unsigned long)vi->visualid);
                return vi;
            }

            if (vi)
            {
                XFree(vi);
            }
        }
    }

    /* Fall back to the server's default visual - good enough, the game
     * only passes this pointer to glXCreateContext, which we ignore. */
    int n = 0;
    tmpl.visualid = 0;
    XVisualInfo *vi = XGetVisualInfo(dpy, 0, &tmpl, &n);

    if (vi && n > 0)
    {
        return vi;
    }

    if (vi)
    {
        XFree(vi);
    }

    return NULL;
}

GLXContext glXCreateContext(Display *dpy, XVisualInfo *vis, GLXContext share, Bool direct)
{
    (void)dpy;
    (void)vis;
    (void)share;
    (void)direct;

    if (sdl_gl_context)
    {
        debug("[graphics] glXCreateContext -> SDL GL context %p\n", sdl_gl_context);
        return (GLXContext)sdl_gl_context;
    }

    /* SDL context creation failed earlier - last-ditch: try the real one. */
    static GLXContext (*real_fn)(Display *, XVisualInfo *, GLXContext, Bool) = NULL;

    if (!real_fn)
    {
        real_fn = (GLXContext (*)(Display *, XVisualInfo *, GLXContext, Bool))dlsym(RTLD_NEXT, "glXCreateContext");
    }

    return real_fn ? real_fn(dpy, vis, share, direct) : NULL;
}

Bool glXMakeCurrent(Display *dpy, GLXDrawable drawable, GLXContext ctx)
{
    (void)dpy;
    (void)drawable;
    (void)ctx;

    if (sdl_gl_context && sdl_window)
    {
        return SDL_GL_MakeCurrent(sdl_window, sdl_gl_context) == 0 ? True : False;
    }

    static Bool (*real_fn)(Display *, GLXDrawable, GLXContext) = NULL;

    if (!real_fn)
    {
        real_fn = (Bool (*)(Display *, GLXDrawable, GLXContext))dlsym(RTLD_NEXT, "glXMakeCurrent");
    }

    return real_fn ? real_fn(dpy, drawable, ctx) : False;
}

/* Scale the finished native-resolution frame up to the window at swap time.
 * The games render everything (including render-to-texture passes copied back
 * by pixel coordinate) at native size, so the frame sits at (0,0,render) in the
 * back buffer; copy it to a texture and redraw it over the whole window,
 * letterboxed, with fixed-function immediate mode. */
static void graphics_present_scale(void)
{
    if (!graphics_present_scale_active) return;

    static int resolved = 0;
    static void (*p_GenTextures)(int, unsigned *);
    static void (*p_BindTexture)(unsigned, unsigned);
    static void (*p_CopyTexImage2D)(unsigned, int, unsigned, int, int, int, int, int);
    static void (*p_CopyTexSubImage2D)(unsigned, int, int, int, int, int, int, int);
    static void (*p_TexParameteri)(unsigned, unsigned, int);
    static void (*p_TexEnvi)(unsigned, unsigned, int);
    static void (*p_Viewport)(int, int, int, int);
    static void (*p_MatrixMode)(unsigned);
    static void (*p_LoadIdentity)(void);
    static void (*p_Ortho)(double, double, double, double, double, double);
    static void (*p_PushMatrix)(void);
    static void (*p_PopMatrix)(void);
    static void (*p_Enable)(unsigned);
    static void (*p_Disable)(unsigned);
    static void (*p_ClearColor)(float, float, float, float);
    static void (*p_Clear)(unsigned);
    static void (*p_Color4f)(float, float, float, float);
    static void (*p_Begin)(unsigned);
    static void (*p_TexCoord2f)(float, float);
    static void (*p_Vertex2f)(float, float);
    static void (*p_End)(void);
    static void (*p_PushAttrib)(unsigned);
    static void (*p_PopAttrib)(void);
    static void (*p_GetIntegerv)(unsigned, int *);
    static void (*p_ActiveTexture)(unsigned);
    static void (*p_UseProgram)(unsigned);
    static void (*p_ReadBuffer)(unsigned);
    static void (*p_DrawBuffer)(unsigned);
    static void (*p_ColorMask)(unsigned char, unsigned char, unsigned char, unsigned char);
    static void (*p_PolygonMode)(unsigned, unsigned);
    static unsigned tex = 0;
    static int tex_w = 0, tex_h = 0;

    if (!resolved)
    {
        resolved = 1;
        p_GenTextures = dlsym(RTLD_NEXT, "glGenTextures");
        p_BindTexture = dlsym(RTLD_NEXT, "glBindTexture");
        p_CopyTexImage2D = dlsym(RTLD_NEXT, "glCopyTexImage2D");
        p_CopyTexSubImage2D = dlsym(RTLD_NEXT, "glCopyTexSubImage2D");
        p_TexParameteri = dlsym(RTLD_NEXT, "glTexParameteri");
        p_TexEnvi = dlsym(RTLD_NEXT, "glTexEnvi");
        p_Viewport = dlsym(RTLD_NEXT, "glViewport");
        p_MatrixMode = dlsym(RTLD_NEXT, "glMatrixMode");
        p_LoadIdentity = dlsym(RTLD_NEXT, "glLoadIdentity");
        p_Ortho = dlsym(RTLD_NEXT, "glOrtho");
        p_PushMatrix = dlsym(RTLD_NEXT, "glPushMatrix");
        p_PopMatrix = dlsym(RTLD_NEXT, "glPopMatrix");
        p_Enable = dlsym(RTLD_NEXT, "glEnable");
        p_Disable = dlsym(RTLD_NEXT, "glDisable");
        p_ClearColor = dlsym(RTLD_NEXT, "glClearColor");
        p_Clear = dlsym(RTLD_NEXT, "glClear");
        p_Color4f = dlsym(RTLD_NEXT, "glColor4f");
        p_Begin = dlsym(RTLD_NEXT, "glBegin");
        p_TexCoord2f = dlsym(RTLD_NEXT, "glTexCoord2f");
        p_Vertex2f = dlsym(RTLD_NEXT, "glVertex2f");
        p_End = dlsym(RTLD_NEXT, "glEnd");
        p_PushAttrib = dlsym(RTLD_NEXT, "glPushAttrib");
        p_PopAttrib = dlsym(RTLD_NEXT, "glPopAttrib");
        p_GetIntegerv = dlsym(RTLD_NEXT, "glGetIntegerv");
        p_ActiveTexture = dlsym(RTLD_NEXT, "glActiveTextureARB");
        p_UseProgram = dlsym(RTLD_NEXT, "glUseProgram");
        p_ReadBuffer = dlsym(RTLD_NEXT, "glReadBuffer");
        p_DrawBuffer = dlsym(RTLD_NEXT, "glDrawBuffer");
        p_ColorMask = dlsym(RTLD_NEXT, "glColorMask");
        p_PolygonMode = dlsym(RTLD_NEXT, "glPolygonMode");
    }
    if (!p_CopyTexImage2D || !p_Begin || !p_PushAttrib || render_width <= 0) return;

    int save_tu = 0x84C0;
    if (p_GetIntegerv) p_GetIntegerv(0x84E0 /* GL_ACTIVE_TEXTURE */, &save_tu);

    p_PushAttrib(0xFFFFFFFFu);
    if (p_UseProgram) p_UseProgram(0);
    if (p_ReadBuffer) p_ReadBuffer(0x0405 /* BACK */);
    if (p_DrawBuffer) p_DrawBuffer(0x0405);
    /* Start from clean texture state: the game may leave cube maps, texgen
     * or extra units enabled (Championship Tuning Race does). */
    for (int u = 3; u >= 0; u--)
    {
        if (p_ActiveTexture) p_ActiveTexture(0x84C0 + u);
        else if (u) continue;
        p_Disable(0x8513); /* TEXTURE_CUBE_MAP */
        p_Disable(0x0DE1); /* TEXTURE_2D */
        p_Disable(0x0C60); p_Disable(0x0C61); p_Disable(0x0C62); p_Disable(0x0C63); /* TEXTURE_GEN_S..Q */
    }
    p_MatrixMode(0x1702 /* TEXTURE */); p_PushMatrix(); p_LoadIdentity();
    p_Disable(0x8620); /* VERTEX_PROGRAM (NV to the game, ARB to Mesa) */
    if (nv_native) { p_Disable(0x8522); p_Disable(0x86DE); p_Disable(0x8870); } /* combiners, texture shader, fragment program */
    p_Disable(0x8804); /* FRAGMENT_PROGRAM_ARB */
    p_Disable(0x0B90); /* STENCIL_TEST */
    p_Disable(0x0BF2); /* COLOR_LOGIC_OP */
    if (p_ColorMask) p_ColorMask(1, 1, 1, 1);
    if (p_PolygonMode) p_PolygonMode(0x0408 /* FRONT_AND_BACK */, 0x1B02 /* FILL */);
    p_Disable(0x0B71); /* DEPTH_TEST */
    p_Disable(0x0B44); /* CULL_FACE */
    p_Disable(0x0BE2); /* BLEND */
    p_Disable(0x0C11); /* SCISSOR_TEST */
    p_Disable(0x0B50); /* LIGHTING */
    p_Disable(0x0B60); /* FOG */
    p_Disable(0x0BC0); /* ALPHA_TEST */
    p_Enable(0x0DE1);  /* TEXTURE_2D */

    if (!tex) p_GenTextures(1, &tex);
    p_BindTexture(0x0DE1, tex);
    p_TexParameteri(0x0DE1, 0x2801, 0x2601); /* MIN_FILTER LINEAR */
    p_TexParameteri(0x0DE1, 0x2800, 0x2601); /* MAG_FILTER LINEAR */
    p_TexParameteri(0x0DE1, 0x2802, 0x812F); /* WRAP_S CLAMP_TO_EDGE */
    p_TexParameteri(0x0DE1, 0x2803, 0x812F); /* WRAP_T CLAMP_TO_EDGE */
    if (tex_w != render_width || tex_h != render_height || !p_CopyTexSubImage2D)
    {
        p_CopyTexImage2D(0x0DE1, 0, 0x1907 /* GL_RGB */, 0, 0, render_width, render_height, 0);
        tex_w = render_width; tex_h = render_height;
    }
    else
    {
        p_CopyTexSubImage2D(0x0DE1, 0, 0, 0, 0, 0, render_width, render_height);
    }
    p_TexEnvi(0x2300 /* TEXTURE_ENV */, 0x2200 /* TEXTURE_ENV_MODE */, 0x1E01 /* REPLACE */);

    p_Viewport(0, 0, window_width, window_height);
    p_MatrixMode(0x1701 /* PROJECTION */); p_PushMatrix(); p_LoadIdentity();
    p_Ortho(0.0, (double)window_width, 0.0, (double)window_height, -1.0, 1.0);
    p_MatrixMode(0x1700 /* MODELVIEW */); p_PushMatrix(); p_LoadIdentity();

    p_ClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    p_Clear(0x4000 /* COLOR_BUFFER_BIT */);
    p_Color4f(1.0f, 1.0f, 1.0f, 1.0f);

    int cx, cy, cw, ch;
    graphics_content_rect(&cx, &cy, &cw, &ch);
    float x0 = (float)cx, y0 = (float)cy, x1 = (float)(cx + cw), y1 = (float)(cy + ch);
    p_Begin(0x0007 /* GL_QUADS */);
    p_TexCoord2f(0.0f, 0.0f); p_Vertex2f(x0, y0);
    p_TexCoord2f(1.0f, 0.0f); p_Vertex2f(x1, y0);
    p_TexCoord2f(1.0f, 1.0f); p_Vertex2f(x1, y1);
    p_TexCoord2f(0.0f, 1.0f); p_Vertex2f(x0, y1);
    p_End();

    p_MatrixMode(0x1702); p_PopMatrix();
    p_MatrixMode(0x1701); p_PopMatrix();
    p_MatrixMode(0x1700); p_PopMatrix();
    p_PopAttrib();
    if (p_ActiveTexture) p_ActiveTexture((unsigned)save_tu);
}

/* Exit is requested from the input thread but carried out here, between
 * frames: exiting under an in-flight draw lets the preload destructor tear
 * the GL context down beneath it and the driver crashes. */
static volatile int exit_requested, exit_claimed;
void graphics_request_exit(void) { exit_requested = 1; }
int graphics_claim_exit(void) { return __sync_lock_test_and_set(&exit_claimed, 1) == 0; }

void glXSwapBuffers(Display *dpy, GLXDrawable drawable)
{
    (void)dpy;
    (void)drawable;

    if (exit_requested && graphics_claim_exit()) exit(0);

    if (sdl_window)
    {
        if (!fb_present()) graphics_present_scale();
        int cx, cy, cw, ch;
        graphics_content_rect(&cx, &cy, &cw, &ch);
        screenshot_capture(cx, cy, cw, ch);
        ws_next_frame();
        SDL_GL_SwapWindow(sdl_window);
        return;
    }

    static void (*real_fn)(Display *, GLXDrawable) = NULL;

    if (!real_fn)
    {
        real_fn = (void (*)(Display *, GLXDrawable))dlsym(RTLD_NEXT, "glXSwapBuffers");
    }

    if (real_fn)
    {
        real_fn(dpy, drawable);
    }
}

/* ===================================================================== *
 *  glXAllocateMemoryNV - the vertex arena                                *
 *                                                                       *
 *  The games call glXAllocateMemoryNV() once at startup to get a ~24 MB  *
 *  block they keep their vertex/index data in, and abort with "Couldn't  *
 *  allocate Video Memory" if it returns NULL. This legacy AGP-memory     *
 *  entry point returns NULL on Mesa and on NVIDIA under PRIME render     *
 *  offload, so hand back a persistently mapped buffer object instead:    *
 *  array and index pointers inside it are passed to GL as offsets into   *
 *  it, so draws read it in place. As client memory, drivers copy it at   *
 *  every draw - over the whole block when the arrays are far apart in    *
 *  it, which ran a 32-bit process out of address space on Adreno.        *
 *  Heap memory is the fallback without buffer storage.                   *
 *  glVertexArrayRangeNV (a pure "this range is fast" hint) is a no-op.   *
 * ===================================================================== */

static unsigned va_buf;
static char *va_base;
static size_t va_size;
static void (*va_BindBuffer)(unsigned, unsigned);
static void (*va_GetIntegerv)(unsigned, int *);

static void *va_create(size_t size)
{
    void (*gen)(int, unsigned *) = SDL_GL_GetProcAddress("glGenBuffers");
    void (*storage)(unsigned, long, const void *, unsigned) = SDL_GL_GetProcAddress("glBufferStorage");
    void *(*map)(unsigned, long, long, unsigned) = SDL_GL_GetProcAddress("glMapBufferRange");
    va_BindBuffer = SDL_GL_GetProcAddress("glBindBuffer");
    va_GetIntegerv = dlsym(RTLD_NEXT, "glGetIntegerv");
    if (!SDL_GL_GetCurrentContext() || !gen || !storage || !map || !va_BindBuffer || !va_GetIntegerv) return NULL;

    /* MAP_READ | MAP_WRITE | MAP_PERSISTENT | MAP_COHERENT */
    const unsigned flags = 0x0001 | 0x0002 | 0x0040 | 0x0080;
    int bound = 0;
    va_GetIntegerv(0x8894 /* ARRAY_BUFFER_BINDING */, &bound);
    gen(1, &va_buf);
    va_BindBuffer(0x8892 /* ARRAY_BUFFER */, va_buf);
    storage(0x8892, (long)size, NULL, flags);
    char *p = map(0x8892, 0, (long)size, flags);
    va_BindBuffer(0x8892, (unsigned)bound);
    if (!p)
    {
        void (*del)(int, const unsigned *) = SDL_GL_GetProcAddress("glDeleteBuffers");
        if (del) del(1, &va_buf);
        va_buf = 0;
        return NULL;
    }
    va_base = p;
    va_size = size;
    fprintf(stderr, "[graphics] vertex arena: %zu bytes in buffer object %u\n", size, va_buf);
    return p;
}

/* For an array or index pointer: if it is in the arena and no buffer object
 * of the game's is bound, bind the arena and turn the pointer into an offset.
 * Returns the target to unbind afterwards with va_unbind, or 0. */
static unsigned va_begin(unsigned target, const void **ptr)
{
    const char *p = *ptr;
    if (!va_buf || p < va_base || p >= va_base + va_size) return 0;
    int bound = 0;
    va_GetIntegerv(target == 0x8892 ? 0x8894 : 0x8895 /* ELEMENT_ARRAY_BUFFER_BINDING */, &bound);
    if (bound) return 0;
    va_BindBuffer(target, va_buf);
    *ptr = (const void *)(size_t)(p - va_base);
    return target;
}

static void va_unbind(unsigned target)
{
    if (target) va_BindBuffer(target, 0);
}

void *glXAllocateMemoryNV(int size, float readfreq, float writefreq, float priority)
{
    (void)readfreq;
    (void)writefreq;
    (void)priority;

    if (size <= 0)
    {
        return NULL;
    }

    void *p = va_buf ? NULL : va_create((size_t)size);
    return p ? p : malloc((size_t)size);
}

void glXFreeMemoryNV(void *pointer)
{
    if (va_buf && pointer == va_base)
    {
        void (*unmap)(unsigned) = SDL_GL_GetProcAddress("glUnmapBuffer");
        void (*del)(int, const unsigned *) = SDL_GL_GetProcAddress("glDeleteBuffers");
        int bound = 0;
        va_GetIntegerv(0x8894, &bound);
        va_BindBuffer(0x8892, va_buf);
        if (unmap) unmap(0x8892);
        va_BindBuffer(0x8892, (unsigned)bound);
        if (del) del(1, &va_buf);
        va_buf = 0;
        va_base = NULL;
        return;
    }
    free(pointer);
}

void glVertexArrayRangeNV(int length, const void *pointer)
{
    (void)length;
    (void)pointer;
}

/* ===================================================================== *
 *  XFree86-VidMode gamma-ramp stubs                                      *
 *                                                                       *
 *  The games poke the display gamma ramp through these; on a windowed /  *
 *  compositor setup that either fails or affects the whole screen, so    *
 *  we just no-op set and return a linear ramp for get.                   *
 * ===================================================================== */

int _XF86VidModeSetGammaRamp(
    void *display,
    int screen,
    int size,
    unsigned short *red,
    unsigned short *green,
    unsigned short *blue)
{
    (void)display;
    (void)screen;
    (void)size;
    (void)red;
    (void)green;
    (void)blue;

    return 1;
}

int _XF86VidModeGetGammaRamp(
    void *display,
    int screen,
    int size,
    unsigned short *red,
    unsigned short *green,
    unsigned short *blue)
{
    (void)display;
    (void)screen;

    if (size > 0)
    {
        for (int i = 0; i < size; i++)
        {
            unsigned short value;

            if (size == 1)
                value = 65535;
            else
                value = (unsigned short)((i * 65535) / (size - 1));

            if (red)
                red[i] = value;

            if (green)
                green[i] = value;

            if (blue)
                blue[i] = value;
        }
    }

    return 1;
}

/* ===================================================================== *
 *  Off-screen frame                                                      *
 *                                                                       *
 *  The game draws into a framebuffer object render_scale times its       *
 *  native size, which is blitted to the window, letterboxed, at swap.    *
 *  Everything the game does in pixels is scaled to match: viewports,     *
 *  frame copies into textures (whose textures are grown to the scaled     *
 *  size, so render-to-texture passes keep the resolution) and            *
 *  glDrawPixels. The frame reaches the window through the chosen filter.  *
 *  Without FBO support it stays in the back buffer and                   *
 *  graphics_present_scale stretches it instead (bilinear only).          *
 * ===================================================================== */

#define FB_FRAMEBUFFER       0x8D40
#define FB_READ_FRAMEBUFFER  0x8CA8
#define FB_DRAW_FRAMEBUFFER  0x8CA9
#define FB_COLOR_ATTACHMENT0 0x8CE0
#define FB_DEPTH_STENCIL     0x821A
#define FB_RENDERBUFFER      0x8D41
#define FB_COMPLETE          0x8CD5

static int render_scale = 1;
static unsigned fb_id, fb_copy, fb_small;
static unsigned fb_colour_tex, fb_depth_rb, fb_small_rb;
static int fb_w, fb_h, fb_max_tex;
static int game_viewport[4];
static unsigned fb_grown[64];
static int fb_ngrown;

static void (*fb_GenFramebuffers)(int, unsigned *);
static void (*fb_BindFramebuffer)(unsigned, unsigned);
static void (*fb_FramebufferTexture2D)(unsigned, unsigned, unsigned, unsigned, int);
static void (*fb_FramebufferRenderbuffer)(unsigned, unsigned, unsigned, unsigned);
static void (*fb_GenRenderbuffers)(int, unsigned *);
static void (*fb_BindRenderbuffer)(unsigned, unsigned);
static void (*fb_RenderbufferStorage)(unsigned, unsigned, int, int);
static unsigned (*fb_CheckFramebufferStatus)(unsigned);
static void (*fb_BlitFramebuffer)(int, int, int, int, int, int, int, int, unsigned, unsigned);
static void (*fb_GenTextures)(int, unsigned *);
static void (*fb_BindTexture)(unsigned, unsigned);
static void (*fb_TexImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
static void (*fb_TexParameteri)(unsigned, unsigned, int);
static void (*fb_GetIntegerv)(unsigned, int *);
static void (*fb_GetTexLevelParameteriv)(unsigned, int, unsigned, int *);
static void (*fb_Viewport)(int, int, int, int);
static void (*fb_Clear)(unsigned);
static void (*fb_ClearColor)(float, float, float, float);
static void (*fb_ColorMask)(unsigned char, unsigned char, unsigned char, unsigned char);
static void (*fb_GetBooleanv)(unsigned, unsigned char *);
static unsigned char (*fb_IsEnabled)(unsigned);
static void (*fb_Enable)(unsigned);
static void (*fb_Disable)(unsigned);

/* Last clear colour the game asked for, restored after the present pass. */
static float game_clear_color[4] = {0.0f, 0.0f, 0.0f, 1.0f};

/* (Re)allocate an RGBA8 texture for drawing into, leaving the game's own
 * binding alone. */
static void fb_texture(unsigned *tex, int w, int h)
{
    int bound = 0;
    fb_GetIntegerv(0x8069 /* TEXTURE_BINDING_2D */, &bound);
    if (!*tex) fb_GenTextures(1, tex);
    fb_BindTexture(0x0DE1, *tex);
    fb_TexImage2D(0x0DE1, 0, 0x8058 /* RGBA8 */, w, h, 0, 0x1908, 0x1401, NULL);
    fb_TexParameteri(0x0DE1, 0x2801 /* MIN_FILTER */, 0x2601 /* LINEAR */);
    fb_TexParameteri(0x0DE1, 0x2800 /* MAG_FILTER */, 0x2601);
    fb_TexParameteri(0x0DE1, 0x2802 /* WRAP_S */, 0x812F /* CLAMP_TO_EDGE */);
    fb_TexParameteri(0x0DE1, 0x2803 /* WRAP_T */, 0x812F);
    fb_TexParameteri(0x0DE1, 0x813D /* MAX_LEVEL */, 0);
    fb_BindTexture(0x0DE1, (unsigned)bound);
}

/* Create (or resize) a framebuffer with an RGBA8 colour buffer (a texture when
 * texture is set, so it can be filtered) and, given a depth renderbuffer, a
 * depth/stencil one. Returns 0 if incomplete. */
static unsigned fb_target(unsigned fb, unsigned *colour, unsigned *depth, int w, int h, int texture)
{
    if (!fb) fb_GenFramebuffers(1, &fb);
    fb_BindFramebuffer(FB_FRAMEBUFFER, fb);
    if (texture)
    {
        fb_texture(colour, w, h);
        fb_FramebufferTexture2D(FB_FRAMEBUFFER, FB_COLOR_ATTACHMENT0, 0x0DE1, *colour, 0);
    }
    else
    {
        if (!*colour) fb_GenRenderbuffers(1, colour);
        fb_BindRenderbuffer(FB_RENDERBUFFER, *colour);
        fb_RenderbufferStorage(FB_RENDERBUFFER, 0x8058 /* RGBA8 */, w, h);
        fb_FramebufferRenderbuffer(FB_FRAMEBUFFER, FB_COLOR_ATTACHMENT0, FB_RENDERBUFFER, *colour);
    }
    if (depth)
    {
        if (!*depth) fb_GenRenderbuffers(1, depth);
        fb_BindRenderbuffer(FB_RENDERBUFFER, *depth);
        fb_RenderbufferStorage(FB_RENDERBUFFER, 0x88F0 /* DEPTH24_STENCIL8 */, w, h);
        fb_FramebufferRenderbuffer(FB_FRAMEBUFFER, FB_DEPTH_STENCIL, FB_RENDERBUFFER, *depth);
    }
    return fb_CheckFramebufferStatus(FB_FRAMEBUFFER) == FB_COMPLETE ? fb : 0;
}

static void fb_init(void)
{
#define FBP(v, n) (v = (__typeof__(v))SDL_GL_GetProcAddress(n))
    if (!FBP(fb_GenFramebuffers, "glGenFramebuffers") || !FBP(fb_BindFramebuffer, "glBindFramebuffer") ||
        !FBP(fb_FramebufferTexture2D, "glFramebufferTexture2D") ||
        !FBP(fb_FramebufferRenderbuffer, "glFramebufferRenderbuffer") ||
        !FBP(fb_GenRenderbuffers, "glGenRenderbuffers") || !FBP(fb_BindRenderbuffer, "glBindRenderbuffer") ||
        !FBP(fb_RenderbufferStorage, "glRenderbufferStorage") ||
        !FBP(fb_CheckFramebufferStatus, "glCheckFramebufferStatus") ||
        !FBP(fb_BlitFramebuffer, "glBlitFramebuffer") || !FBP(fb_GenTextures, "glGenTextures") ||
        !FBP(fb_BindTexture, "glBindTexture") || !FBP(fb_TexImage2D, "glTexImage2D") ||
        !FBP(fb_TexParameteri, "glTexParameteri") || !FBP(fb_GetIntegerv, "glGetIntegerv") ||
        !FBP(fb_GetTexLevelParameteriv, "glGetTexLevelParameteriv") || !FBP(fb_Viewport, "glViewport") ||
        !FBP(fb_Clear, "glClear") || !FBP(fb_ClearColor, "glClearColor") || !FBP(fb_ColorMask, "glColorMask") ||
        !FBP(fb_GetBooleanv, "glGetBooleanv") || !FBP(fb_IsEnabled, "glIsEnabled") ||
        !FBP(fb_Enable, "glEnable") || !FBP(fb_Disable, "glDisable"))
    {
        fprintf(stderr, "[graphics] no framebuffer objects, presenting from the back buffer\n");
        ws_unavailable = 1;
        graphics_recompute_letterbox();
        return;
    }
#undef FBP
    fb_GenFramebuffers(1, &fb_copy);
    fb_resize();
}

/* (Re)size the off-screen frame to the current render size. */
static void fb_resize(void)
{
    if (!fb_copy) return;

    const gaelco_config_t *cfg = config_get();
    int max_rb = 0;
    fb_GetIntegerv(0x84E8 /* MAX_RENDERBUFFER_SIZE */, &max_rb);
    fb_GetIntegerv(0x0D33 /* MAX_TEXTURE_SIZE */, &fb_max_tex);

    int cx, cy, cw, ch;
    graphics_content_rect(&cx, &cy, &cw, &ch);
    /* auto: the smallest whole multiple that covers the output, or native for
     * FSR, which needs a smaller frame to upscale */
    render_scale = cfg->render_scale ? cfg->render_scale
                 : cfg->filter == FILTER_FSR ? 1 : (ch + render_height - 1) / render_height;
    while (render_scale > 1 && (frame_width() * render_scale > max_rb || render_height * render_scale > max_rb))
        render_scale--;
    if (render_scale < 1) render_scale = 1;

    fb_w = frame_width() * render_scale;
    fb_h = render_height * render_scale;
    unsigned fb = fb_target(fb_id, &fb_colour_tex, &fb_depth_rb, fb_w, fb_h, 1);
    if (!fb)
    {
        fb_BindFramebuffer(FB_FRAMEBUFFER, 0);
        fb_id = 0;
        render_scale = 1;
        fprintf(stderr, "[graphics] off-screen frame incomplete, presenting from the back buffer\n");
        ws_unavailable = 1;
        graphics_recompute_letterbox();
        return;
    }
    fb_id = fb;
    if (fb_small) fb_small = fb_target(fb_small, &fb_small_rb, NULL, render_width, render_height, 0);
    fb_BindFramebuffer(FB_FRAMEBUFFER, fb_id);
    fb_Viewport(0, 0, fb_w, fb_h);
    game_viewport[2] = render_width;
    game_viewport[3] = render_height;
    fb_Clear(0x4000 | 0x0100 | 0x0400);
    ws_full = 1;
    fprintf(stderr, "[graphics] off-screen frame %dx%d (render scale %d%s)\n", fb_w, fb_h, render_scale,
        ws_off ? ", widescreen" : "");
}

/* ===================================================================== *
 *  Present filters                                                       *
 *                                                                       *
 *  Shader passes that scale the off-screen frame to the window:          *
 *  sharp bilinear, AMD FSR 1 (EASU upscale + RCAS sharpen) and a CRT     *
 *  look. Bilinear and nearest are plain blits in fb_present.             *
 * ===================================================================== */

static const char *fl_vertex =
    "#version 130\n"
    "out vec2 uv;\n"
    "void main() { uv = gl_MultiTexCoord0.xy; gl_Position = gl_Vertex; }\n";

#define FL_HEADER \
    "#version 130\n" \
    "uniform sampler2D src;\n" \
    "uniform vec2 src_size;\n" /* texels in src */ \
    "uniform vec2 out_size;\n" /* pixels drawn */ \
    "uniform vec2 lines;\n"    /* the game's own resolution */ \
    "in vec2 uv;\n"

static const char *fl_plain = FL_HEADER
    "void main() { gl_FragColor = texture(src, uv); }\n";

/* Keisho's sharp bilinear: hold each texel and blend only in the screen pixel
 * straddling a texel edge. */
static const char *fl_sharp = FL_HEADER
    "void main() {\n"
    "    vec2 t = uv * src_size;\n"
    "    vec2 centre = floor(t) + 0.5;\n"
    "    vec2 at = centre + clamp((t - centre) * (out_size / src_size), -0.5, 0.5);\n"
    "    gl_FragColor = texture(src, at / src_size);\n"
    "}\n";

/* FSR 1 EASU and RCAS, after AMD FidelityFX Super Resolution 1.0:
 * Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE. */
static const char *fl_easu = FL_HEADER
    "vec3 tap(vec2 p) { return texelFetch(src, clamp(ivec2(p), ivec2(0), ivec2(src_size) - 1), 0).rgb; }\n"
    "float luma(vec3 c) { return c.g + 0.5 * (c.r + c.b); }\n"
    "void setf(inout vec2 dir, inout float len, float w, float a, float b, float c, float d, float e) {\n"
    "    float lx = max(abs(d - c), abs(c - b)), dx = d - b;\n"
    "    lx = clamp(abs(dx) / max(lx, 1e-5), 0.0, 1.0);\n"
    "    float ly = max(abs(e - c), abs(c - a)), dy = e - a;\n"
    "    ly = clamp(abs(dy) / max(ly, 1e-5), 0.0, 1.0);\n"
    "    dir += vec2(dx, dy) * w;\n"
    "    len += (lx * lx + ly * ly) * w;\n"
    "}\n"
    "void tapf(inout vec3 ac, inout float aw, vec2 off, vec2 dir, vec2 len, float lob, float clp, vec3 c) {\n"
    "    vec2 v = vec2(dot(off, dir), dot(off, vec2(-dir.y, dir.x))) * len;\n"
    "    float d2 = min(dot(v, v), clp);\n"
    "    float wb = 0.4 * d2 - 1.0, wa = lob * d2 - 1.0;\n"
    "    wb = 1.5625 * wb * wb - 0.5625;\n"
    "    float w = wb * wa * wa;\n"
    "    ac += c * w;\n"
    "    aw += w;\n"
    "}\n"
    "void main() {\n"
    "    vec2 pp = uv * src_size - 0.5;\n"
    "    vec2 fp = floor(pp);\n"
    "    pp -= fp;\n"
    /*      b c
     *    e f g h
     *    i j k l
     *      n o      */
    "    vec3 b = tap(fp + vec2(0, -1)), c = tap(fp + vec2(1, -1));\n"
    "    vec3 e = tap(fp + vec2(-1, 0)), f = tap(fp), g = tap(fp + vec2(1, 0)), h = tap(fp + vec2(2, 0));\n"
    "    vec3 i = tap(fp + vec2(-1, 1)), j = tap(fp + vec2(0, 1)), k = tap(fp + vec2(1, 1)), l = tap(fp + vec2(2, 1));\n"
    "    vec3 n = tap(fp + vec2(0, 2)), o = tap(fp + vec2(1, 2));\n"
    "    float bL = luma(b), cL = luma(c), eL = luma(e), fL = luma(f), gL = luma(g), hL = luma(h);\n"
    "    float iL = luma(i), jL = luma(j), kL = luma(k), lL = luma(l), nL = luma(n), oL = luma(o);\n"
    "    vec2 dir = vec2(0.0);\n"
    "    float len = 0.0;\n"
    "    setf(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);\n"
    "    setf(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);\n"
    "    setf(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);\n"
    "    setf(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);\n"
    "    float dr = dot(dir, dir);\n"
    "    bool zero = dr < 1.0 / 32768.0;\n"
    "    dir = zero ? vec2(1.0, 0.0) : dir * inversesqrt(dr);\n"
    "    len *= 0.5;\n"
    "    len *= len;\n"
    "    float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));\n"
    "    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);\n"
    "    float lob = 0.5 - 0.29 * len, clp = 1.0 / lob;\n"
    "    vec3 ac = vec3(0.0);\n"
    "    float aw = 0.0;\n"
    "    tapf(ac, aw, vec2(0, -1) - pp, dir, len2, lob, clp, b);\n"
    "    tapf(ac, aw, vec2(1, -1) - pp, dir, len2, lob, clp, c);\n"
    "    tapf(ac, aw, vec2(-1, 1) - pp, dir, len2, lob, clp, i);\n"
    "    tapf(ac, aw, vec2(0, 1) - pp, dir, len2, lob, clp, j);\n"
    "    tapf(ac, aw, vec2(0, 0) - pp, dir, len2, lob, clp, f);\n"
    "    tapf(ac, aw, vec2(-1, 0) - pp, dir, len2, lob, clp, e);\n"
    "    tapf(ac, aw, vec2(1, 1) - pp, dir, len2, lob, clp, k);\n"
    "    tapf(ac, aw, vec2(2, 1) - pp, dir, len2, lob, clp, l);\n"
    "    tapf(ac, aw, vec2(2, 0) - pp, dir, len2, lob, clp, h);\n"
    "    tapf(ac, aw, vec2(1, 0) - pp, dir, len2, lob, clp, g);\n"
    "    tapf(ac, aw, vec2(1, 2) - pp, dir, len2, lob, clp, o);\n"
    "    tapf(ac, aw, vec2(0, 2) - pp, dir, len2, lob, clp, n);\n"
    /* clamp to the nearest four texels to stop ringing */
    "    vec3 lo = min(min(f, g), min(j, k)), hi = max(max(f, g), max(j, k));\n"
    "    gl_FragColor = vec4(clamp(ac / aw, lo, hi), 1.0);\n"
    "}\n";

static const char *fl_rcas = FL_HEADER
    "vec3 tap(ivec2 p) { return texelFetch(src, clamp(p, ivec2(0), ivec2(src_size) - 1), 0).rgb; }\n"
    "void main() {\n"
    "    ivec2 p = ivec2(uv * src_size);\n"
    "    vec3 b = tap(p + ivec2(0, -1)), d = tap(p + ivec2(-1, 0)), e = tap(p);\n"
    "    vec3 f = tap(p + ivec2(1, 0)), h = tap(p + ivec2(0, 1));\n"
    "    vec3 lo = min(min(b, d), min(f, h)), hi = max(max(b, d), max(f, h));\n"
    "    vec3 hit_lo = min(lo, e) / max(4.0 * hi, 1e-5);\n"
    "    vec3 hit_hi = (1.0 - max(hi, e)) / min(4.0 * lo - 4.0, -1e-5);\n"
    "    vec3 lobe3 = max(-hit_lo, hit_hi);\n"
    "    float lobe = max(-0.1875, min(max(lobe3.r, max(lobe3.g, lobe3.b)), 0.0)) * exp2(-0.2);\n"
    "    gl_FragColor = vec4((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0), 1.0);\n"
    "}\n";

/* The CRT filter from Keisho's present shader: scanlines on the game's own
 * lines, an aperture grille on screen columns, glow and optional curvature.
 * crt = scanline, mask, glow, curvature strengths, 0..1. */
static const char *fl_crt = FL_HEADER
    "uniform vec4 crt;\n"
    "vec2 sample_uv(vec2 p) {\n"
    "    vec2 scale = out_size / src_size;\n"
    "    vec2 t = p * src_size;\n"
    "    vec2 centre = floor(t) + 0.5;\n"
    "    return (centre + clamp((t - centre) * scale, -0.5, 0.5)) / src_size;\n"
    "}\n"
    "vec2 curve(vec2 p, float amount) {\n"
    "    vec2 c = p * 2.0 - 1.0;\n"
    "    c *= 1.0 + amount * dot(c.yx, c.yx) * 0.25;\n"
    "    return c * 0.5 + 0.5;\n"
    "}\n"
    "void main() {\n"
    "    vec2 frame = uv;\n"
    "    if (crt.w > 0.0) {\n"
    "        frame = curve(frame, crt.w);\n"
    "        if (frame.x < 0.0 || frame.x > 1.0 || frame.y < 0.0 || frame.y > 1.0) {\n"
    "            gl_FragColor = vec4(0.0, 0.0, 0.0, 1.0);\n"
    "            return;\n"
    "        }\n"
    "    }\n"
    "    vec3 colour = texture(src, sample_uv(frame)).rgb;\n"
    "    if (crt.z > 0.0) {\n"
    "        vec2 r = 1.0 / lines;\n"
    "        vec2 at = sample_uv(frame);\n"
    "        vec3 blur = texture(src, at + vec2(r.x, 0.0)).rgb + texture(src, at - vec2(r.x, 0.0)).rgb\n"
    "                  + texture(src, at + vec2(0.0, r.y)).rgb + texture(src, at - vec2(0.0, r.y)).rgb;\n"
    "        colour = mix(colour, max(colour, blur * 0.25), crt.z);\n"
    "    }\n"
    "    if (crt.x > 0.0) {\n"
    "        float s = 0.5 + 0.5 * cos(6.2831853 * frame.y * lines.y);\n"
    "        colour *= 1.0 - crt.x * s;\n"
    "    }\n"
    "    if (crt.y > 0.0) {\n"
    "        int phase = int(mod(frame.x * out_size.x, 3.0));\n"
    "        vec3 tint = phase == 0 ? vec3(1.0, 0.7, 0.7) : phase == 1 ? vec3(0.7, 1.0, 0.7) : vec3(0.7, 0.7, 1.0);\n"
    "        colour *= mix(vec3(1.0), tint, crt.y);\n"
    "    }\n"
    "    gl_FragColor = vec4(colour, 1.0);\n"
    "}\n";

enum { FL_PLAIN, FL_SHARP, FL_EASU, FL_RCAS, FL_CRT, FL_COUNT };
static const char **fl_sources[FL_COUNT] = { &fl_plain, &fl_sharp, &fl_easu, &fl_rcas, &fl_crt };
static unsigned fl_prog[FL_COUNT];
static int fl_failed;
static unsigned fl_mid, fl_mid_tex;
static int fl_mid_w, fl_mid_h;

static unsigned (*fl_CreateShader)(unsigned);
static void (*fl_ShaderSource)(unsigned, int, const char *const *, const int *);
static void (*fl_CompileShader)(unsigned);
static void (*fl_GetShaderiv)(unsigned, unsigned, int *);
static void (*fl_GetShaderInfoLog)(unsigned, int, int *, char *);
static unsigned (*fl_CreateProgram)(void);
static void (*fl_AttachShader)(unsigned, unsigned);
static void (*fl_LinkProgram)(unsigned);
static void (*fl_GetProgramiv)(unsigned, unsigned, int *);
static void (*fl_UseProgram)(unsigned);
static int (*fl_GetUniformLocation)(unsigned, const char *);
static void (*fl_Uniform1i)(int, int);
static void (*fl_Uniform2f)(int, float, float);
static void (*fl_Uniform4f)(int, float, float, float, float);
static void (*fl_ActiveTexture)(unsigned);
static void (*fl_PushAttrib)(unsigned);
static void (*fl_PopAttrib)(void);
static void (*fl_PolygonMode)(unsigned, unsigned);
static void (*fl_Begin)(unsigned);
static void (*fl_End)(void);
static void (*fl_TexCoord2f)(float, float);
static void (*fl_Vertex2f)(float, float);

static unsigned fl_shader(unsigned type, const char *src)
{
    unsigned sh = fl_CreateShader(type);
    int ok = 0;
    fl_ShaderSource(sh, 1, &src, NULL);
    fl_CompileShader(sh);
    fl_GetShaderiv(sh, 0x8B81 /* COMPILE_STATUS */, &ok);
    if (!ok)
    {
        char log[1024] = "";
        fl_GetShaderInfoLog(sh, sizeof(log), NULL, log);
        fprintf(stderr, "[graphics] filter shader failed: %s\n", log);
        return 0;
    }
    return sh;
}

static unsigned fl_program(int which)
{
    if (fl_prog[which] || fl_failed) return fl_prog[which];

    static int resolved;
    if (!resolved)
    {
        resolved = 1;
#define FLP(v, n) (v = (__typeof__(v))SDL_GL_GetProcAddress(n))
        if (!FLP(fl_CreateShader, "glCreateShader") || !FLP(fl_ShaderSource, "glShaderSource") ||
            !FLP(fl_CompileShader, "glCompileShader") || !FLP(fl_GetShaderiv, "glGetShaderiv") ||
            !FLP(fl_GetShaderInfoLog, "glGetShaderInfoLog") || !FLP(fl_CreateProgram, "glCreateProgram") ||
            !FLP(fl_AttachShader, "glAttachShader") || !FLP(fl_LinkProgram, "glLinkProgram") ||
            !FLP(fl_GetProgramiv, "glGetProgramiv") || !FLP(fl_UseProgram, "glUseProgram") ||
            !FLP(fl_GetUniformLocation, "glGetUniformLocation") || !FLP(fl_Uniform1i, "glUniform1i") ||
            !FLP(fl_Uniform2f, "glUniform2f") ||
            !FLP(fl_Uniform4f, "glUniform4f") || !FLP(fl_ActiveTexture, "glActiveTexture") ||
            !FLP(fl_PushAttrib, "glPushAttrib") || !FLP(fl_PopAttrib, "glPopAttrib") ||
            !FLP(fl_PolygonMode, "glPolygonMode") || !FLP(fl_Begin, "glBegin") || !FLP(fl_End, "glEnd") ||
            !FLP(fl_TexCoord2f, "glTexCoord2f") || !FLP(fl_Vertex2f, "glVertex2f"))
            fl_failed = 1;
#undef FLP
    }

    unsigned vs = fl_failed ? 0 : fl_shader(0x8B31 /* VERTEX_SHADER */, fl_vertex);
    unsigned fs = vs ? fl_shader(0x8B30 /* FRAGMENT_SHADER */, *fl_sources[which]) : 0;
    int ok = 0;
    if (fs)
    {
        unsigned prog = fl_CreateProgram();
        fl_AttachShader(prog, vs);
        fl_AttachShader(prog, fs);
        fl_LinkProgram(prog);
        fl_GetProgramiv(prog, 0x8B82 /* LINK_STATUS */, &ok);
        if (ok) fl_prog[which] = prog;
    }
    if (!ok)
    {
        fl_failed = 1;
        fprintf(stderr, "[graphics] filter unavailable, using bilinear\n");
    }
    return fl_prog[which];
}

/* Draw tex (sw x sh texels) over the viewport x,y,w,h of the bound framebuffer. */
static void fl_pass(unsigned prog, unsigned tex, int sw, int sh, int x, int y, int w, int h)
{
    fb_Viewport(x, y, w, h);
    fl_UseProgram(prog);
    fl_Uniform1i(fl_GetUniformLocation(prog, "src"), 0);
    fl_Uniform2f(fl_GetUniformLocation(prog, "src_size"), (float)sw, (float)sh);
    fl_Uniform2f(fl_GetUniformLocation(prog, "out_size"), (float)w, (float)h);
    fl_Uniform2f(fl_GetUniformLocation(prog, "lines"), (float)render_width, (float)render_height);
    const gaelco_config_t *cfg = config_get();
    fl_Uniform4f(fl_GetUniformLocation(prog, "crt"), cfg->crt_scanline / 100.0f, cfg->crt_mask / 100.0f,
        cfg->crt_glow / 100.0f, cfg->crt_curvature / 100.0f);
    fb_BindTexture(0x0DE1, tex);
    fl_Begin(0x0007 /* QUADS */);
    fl_TexCoord2f(0.0f, 0.0f); fl_Vertex2f(-1.0f, -1.0f);
    fl_TexCoord2f(1.0f, 0.0f); fl_Vertex2f(1.0f, -1.0f);
    fl_TexCoord2f(1.0f, 1.0f); fl_Vertex2f(1.0f, 1.0f);
    fl_TexCoord2f(0.0f, 1.0f); fl_Vertex2f(-1.0f, 1.0f);
    fl_End();
}

/* Run the configured shader filter into the window's x,y,w,h. Returns 0 to
 * leave it to the blit. */
static int fl_present(int x, int y, int w, int h)
{
    int filter = config_get()->filter;
    if (filter != FILTER_SHARP && filter != FILTER_FSR && filter != FILTER_CRT) return 0;

    int fsr = filter == FILTER_FSR;
    /* EASU only upscales; below that FSR is a bilinear scale and RCAS */
    unsigned first = fl_program(!fsr ? (filter == FILTER_SHARP ? FL_SHARP : FL_CRT) : w > fb_w ? FL_EASU : FL_PLAIN);
    unsigned rcas = fsr ? fl_program(FL_RCAS) : 0;
    if (!first || (fsr && !rcas)) return 0;

    if (fsr && (fl_mid_w != w || fl_mid_h != h))
    {
        fl_mid = fb_target(fl_mid, &fl_mid_tex, NULL, w, h, 1);
        fl_mid_w = w;
        fl_mid_h = h;
        fb_BindFramebuffer(FB_READ_FRAMEBUFFER, fb_id);
        fb_BindFramebuffer(FB_DRAW_FRAMEBUFFER, 0);
    }
    if (fsr && !fl_mid) return 0;

    int unit = 0x84C0, prog = 0;
    fb_GetIntegerv(0x84E0 /* ACTIVE_TEXTURE */, &unit);
    fb_GetIntegerv(0x8B8D /* CURRENT_PROGRAM */, &prog);
    fl_PushAttrib(0xFFFFFFFFu);
    fl_ActiveTexture(0x84C0);
    /* Leave out everything the game may have left switched on. */
    static const unsigned off[] = {
        0x0B71 /* DEPTH_TEST */, 0x0B90 /* STENCIL_TEST */, 0x0BE2 /* BLEND */, 0x0B44 /* CULL_FACE */,
        0x0BC0 /* ALPHA_TEST */, 0x0BF2 /* COLOR_LOGIC_OP */, 0x8620 /* VERTEX_PROGRAM */,
        0x8804 /* FRAGMENT_PROGRAM_ARB */, 0x0B60 /* FOG */,
    };
    for (unsigned i = 0; i < sizeof(off) / sizeof(off[0]); i++) fb_Disable(off[i]);
    if (nv_native) { fb_Disable(0x8522); fb_Disable(0x86DE); fb_Disable(0x8870); }
    fl_PolygonMode(0x0408 /* FRONT_AND_BACK */, 0x1B02 /* FILL */);

    if (fsr)
    {
        fb_BindFramebuffer(FB_DRAW_FRAMEBUFFER, fl_mid);
        fl_pass(first, fb_colour_tex, fb_w, fb_h, 0, 0, w, h);
        fb_BindFramebuffer(FB_DRAW_FRAMEBUFFER, 0);
        fl_pass(rcas, fl_mid_tex, w, h, x, y, w, h);
    }
    else
        fl_pass(first, fb_colour_tex, fb_w, fb_h, x, y, w, h);

    fl_UseProgram((unsigned)prog);
    fl_PopAttrib();
    fl_ActiveTexture((unsigned)unit);
    return 1;
}

/* Scale the finished frame into the window. */
static int fb_present(void)
{
    if (!fb_id) return 0;

    int cx, cy, cw, ch;
    unsigned char mask[4];
    unsigned char scissor = fb_IsEnabled(0x0C11 /* SCISSOR_TEST */);
    graphics_content_rect(&cx, &cy, &cw, &ch);
    fb_GetBooleanv(0x0C23 /* COLOR_WRITEMASK */, mask);
    if (scissor) fb_Disable(0x0C11);
    fb_ColorMask(1, 1, 1, 1);

    fb_BindFramebuffer(FB_READ_FRAMEBUFFER, fb_id);
    fb_BindFramebuffer(FB_DRAW_FRAMEBUFFER, 0);
    fb_ClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    fb_Clear(0x4000 /* COLOR_BUFFER_BIT */);
    if (!fl_present(cx, cy, cw, ch))
    {
        int exact = cw % fb_w == 0 && ch % fb_h == 0;
        int nearest = exact || config_get()->filter == FILTER_NEAREST;
        fb_BlitFramebuffer(0, 0, fb_w, fb_h, cx, cy, cx + cw, cy + ch, 0x4000,
            nearest ? 0x2600 /* NEAREST */ : 0x2601 /* LINEAR */);
    }
    fb_BindFramebuffer(FB_FRAMEBUFFER, fb_id);

    fb_ClearColor(game_clear_color[0], game_clear_color[1], game_clear_color[2], game_clear_color[3]);
    fb_ColorMask(mask[0], mask[1], mask[2], mask[3]);
    if (scissor) fb_Enable(0x0C11);
    return 1;
}

/* Grow a texture the game copies frames into to the scaled size, so the copy
 * keeps the resolution. Only plain colour formats, which can be blitted to. */
static int fb_grow(unsigned target, unsigned tex)
{
    for (int i = 0; i < fb_ngrown; i++)
        if (fb_grown[i] == tex) return 1;
    if (fb_ngrown == (int)(sizeof(fb_grown) / sizeof(fb_grown[0]))) return 0;

    int w = 0, h = 0, fmt = 0;
    fb_GetTexLevelParameteriv(target, 0, 0x1000 /* WIDTH */, &w);
    fb_GetTexLevelParameteriv(target, 0, 0x1001 /* HEIGHT */, &h);
    fb_GetTexLevelParameteriv(target, 0, 0x1003 /* INTERNAL_FORMAT */, &fmt);
    if (w <= 0 || h <= 0 || w * render_scale > fb_max_tex || h * render_scale > fb_max_tex) return 0;
    if (fmt != 3 && fmt != 4 && fmt != 0x1907 && fmt != 0x1908 && fmt != 0x8051 && fmt != 0x8058) return 0;

    int cube = target != 0x0DE1;
    for (unsigned face = cube ? 0x8515 : target; face <= (cube ? 0x851Au : target); face++)
        fb_TexImage2D(face, 0, fmt, w * render_scale, h * render_scale, 0, 0x1908, 0x1401, NULL);
    /* the smaller mip levels no longer match */
    fb_TexParameteri(cube ? 0x8513 : 0x0DE1, 0x813D /* TEXTURE_MAX_LEVEL */, 0);
    fb_grown[fb_ngrown++] = tex;
    return 1;
}

static void fb_forget(unsigned tex)
{
    for (int i = 0; i < fb_ngrown; i++)
        if (fb_grown[i] == tex) { fb_grown[i] = fb_grown[--fb_ngrown]; return; }
}

static unsigned fb_bound(unsigned target)
{
    int tex = 0;
    fb_GetIntegerv(target == 0x0DE1 ? 0x8069 /* TEXTURE_BINDING_2D */ : 0x8514 /* TEXTURE_BINDING_CUBE_MAP */, &tex);
    return (unsigned)tex;
}

void glCopyTexSubImage2D(unsigned target, int level, int xoff, int yoff, int x, int y, int w, int h)
{
    static void (*real)(unsigned, int, int, int, int, int, int, int);
    if (!real) real = (__typeof__(real))dlsym(RTLD_NEXT, "glCopyTexSubImage2D");
    int s = render_scale;
    int cube = target >= 0x8515 && target <= 0x851A;
    if (!fb_id || s == 1 || (target != 0x0DE1 && !cube))
    {
        if (real) real(target, level, xoff, yoff, fb_id ? x + ws_off : x, y, w, h);
        return;
    }
    x += ws_off;

    unsigned tex = fb_bound(target);
    if (level == 0 && tex && fb_grow(target, tex))
    {
        fb_BindFramebuffer(FB_DRAW_FRAMEBUFFER, fb_copy);
        fb_FramebufferTexture2D(FB_DRAW_FRAMEBUFFER, FB_COLOR_ATTACHMENT0, target, tex, 0);
        fb_BlitFramebuffer(x * s, y * s, (x + w) * s, (y + h) * s,
            xoff * s, yoff * s, (xoff + w) * s, (yoff + h) * s, 0x4000, 0x2600);
        fb_BindFramebuffer(FB_DRAW_FRAMEBUFFER, fb_id);
        return;
    }

    /* Anything else gets a native-size copy, scaled down first. */
    if (!fb_small && !(fb_small = fb_target(0, &fb_small_rb, NULL, render_width, render_height, 0)))
    {
        fb_BindFramebuffer(FB_FRAMEBUFFER, fb_id);
        return;
    }
    fb_BindFramebuffer(FB_DRAW_FRAMEBUFFER, fb_small);
    fb_BlitFramebuffer(x * s, y * s, (x + w) * s, (y + h) * s, x - ws_off, y, x - ws_off + w, y + h, 0x4000, 0x2601);
    fb_BindFramebuffer(FB_READ_FRAMEBUFFER, fb_small);
    if (real) real(target, level, xoff, yoff, x - ws_off, y, w, h);
    fb_BindFramebuffer(FB_FRAMEBUFFER, fb_id);
}

void glTexImage2D(unsigned target, int level, int ifmt, int w, int h, int border, unsigned fmt, unsigned type, const void *px)
{
    static void (*real)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
    if (!real) real = (__typeof__(real))dlsym(RTLD_NEXT, "glTexImage2D");
    if (fb_ngrown && level == 0 && (target == 0x0DE1 || (target >= 0x8515 && target <= 0x851A)))
        fb_forget(fb_bound(target));
    if (real) real(target, level, ifmt, w, h, border, fmt, type, px);
}

void glDeleteTextures(int n, const unsigned *textures)
{
    static void (*real)(int, const unsigned *);
    if (!real) real = (__typeof__(real))dlsym(RTLD_NEXT, "glDeleteTextures");
    for (int i = 0; fb_ngrown && i < n; i++) fb_forget(textures[i]);
    if (real) real(n, textures);
}

/* The game names the window's buffers; with the frame off-screen they are the
 * FBO's colour attachment. */
static unsigned fb_buffer(unsigned mode)
{
    return fb_id && mode != 0 /* NONE */ ? FB_COLOR_ATTACHMENT0 : mode;
}

void glDrawBuffer(unsigned mode)
{
    static void (*real)(unsigned);
    if (!real) real = (__typeof__(real))dlsym(RTLD_NEXT, "glDrawBuffer");
    if (real) real(fb_buffer(mode));
}

void glReadBuffer(unsigned mode)
{
    static void (*real)(unsigned);
    if (!real) real = (__typeof__(real))dlsym(RTLD_NEXT, "glReadBuffer");
    if (real) real(fb_buffer(mode));
}

/* The games draw their full-screen pictures (test card, loading screens) as
 * RGB bytes. They go through a texture and a blit into the off-screen frame:
 * Adreno's freedreno drew them as a flat colour. */
static unsigned dp_fb, dp_tex;
static int dp_w, dp_h;

static int dp_blit(int w, int h, unsigned fmt, unsigned type, const void *px, float x, float y, int s)
{
    if (!fb_id || type != 0x1401 /* UNSIGNED_BYTE */ || (fmt != 0x1907 /* RGB */ && fmt != 0x1908 /* RGBA */) || w <= 0 || h <= 0)
        return 0;
    if (dp_w != w || dp_h != h)
    {
        dp_fb = fb_target(dp_fb, &dp_tex, NULL, w, h, 1);
        dp_w = dp_fb ? w : 0;
        dp_h = dp_fb ? h : 0;
        fb_BindFramebuffer(FB_FRAMEBUFFER, fb_id);
        if (!dp_fb) return 0;
    }
    int bound = 0;
    fb_GetIntegerv(0x8069 /* TEXTURE_BINDING_2D */, &bound);
    fb_BindTexture(0x0DE1, dp_tex);
    fb_TexImage2D(0x0DE1, 0, 0x8058 /* RGBA8 */, w, h, 0, fmt, type, px);
    fb_BindTexture(0x0DE1, (unsigned)bound);
    fb_BindFramebuffer(FB_READ_FRAMEBUFFER, dp_fb);
    fb_BindFramebuffer(FB_DRAW_FRAMEBUFFER, fb_id);
    int x0 = (int)(x + 0.5f), y0 = (int)(y + 0.5f);
    fb_BlitFramebuffer(0, 0, w, h, x0, y0, x0 + w * s, y0 + h * s, 0x4000 /* COLOR_BUFFER_BIT */, 0x2600 /* NEAREST */);
    fb_BindFramebuffer(FB_FRAMEBUFFER, fb_id);
    return 1;
}

void glDrawPixels(int w, int h, unsigned fmt, unsigned type, const void *px)
{
    static void (*real)(int, int, unsigned, unsigned, const void *);
    static void (*zoom)(float, float);
    if (!real) real = (__typeof__(real))dlsym(RTLD_NEXT, "glDrawPixels");
    if (!zoom) zoom = (__typeof__(zoom))dlsym(RTLD_NEXT, "glPixelZoom");
    static void (*getf)(unsigned, float *);
    static void (*geti)(unsigned, int *);
    static void (*bitmap)(int, int, float, float, float, float, const unsigned char *);
    if (!getf) getf = (__typeof__(getf))dlsym(RTLD_NEXT, "glGetFloatv");
    if (!geti) geti = (__typeof__(geti))dlsym(RTLD_NEXT, "glGetIntegerv");
    if (!bitmap) bitmap = (__typeof__(bitmap))dlsym(RTLD_NEXT, "glBitmap");
    int s = fb_id ? render_scale : 1;
    float pos[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    int valid = 1;
    if (getf) getf(0x0B07 /* CURRENT_RASTER_POSITION */, pos);
    if (geti) geti(0x0B08 /* CURRENT_RASTER_POSITION_VALID */, &valid);
    if (!valid) return;
    /* In the widened full frame the raster position lands stretched; move it
     * to where the game's pixel sits in the middle. */
    float shift = 0.0f;
    if (fb_id && ws_off && ws_full)
        shift = (pos[0] * render_width / fb_w + ws_off) * s - pos[0];
    if (dp_blit(w, h, fmt, type, px, pos[0] + shift, pos[1], s)) return;

    if (shift != 0.0f && bitmap) bitmap(0, 0, 0.0f, 0.0f, shift, 0.0f, NULL);
    if (s > 1 && zoom) zoom((float)s, (float)s);
    if (real) real(w, h, fmt, type, px);
    if (s > 1 && zoom) zoom(1.0f, 1.0f);
    if (shift != 0.0f && bitmap) bitmap(0, 0, 0.0f, 0.0f, -shift, 0.0f, NULL);
}

void glClearColor(float r, float g, float b, float a)
{
    static void (*real)(float, float, float, float);
    if (!real) real = (__typeof__(real))dlsym(RTLD_NEXT, "glClearColor");
    game_clear_color[0] = r;
    game_clear_color[1] = g;
    game_clear_color[2] = b;
    game_clear_color[3] = a;
    if (real) real(r, g, b, a);
}

void glViewport(int x, int y, int width, int height)
{
    static void (*real)(int, int, int, int);
    if (!real) real = (__typeof__(real))dlsym(RTLD_NEXT, "glViewport");
    int s = fb_id ? render_scale : 1;
    game_viewport[0] = x;
    game_viewport[1] = y;
    game_viewport[2] = width;
    game_viewport[3] = height;
    /* The full frame widens; anything smaller keeps its place in the middle. */
    ws_full = x == 0 && y == 0 && width == render_width && height == render_height;
    if (!real) return;
    if (ws_off && ws_full) real(0, 0, fb_w, fb_h);
    else real((x + (fb_id ? ws_off : 0)) * s, y * s, width * s, height * s);
}

/* Report the game's own viewport back to it, not the scaled one. */
void glGetIntegerv(unsigned pname, int *v)
{
    static void (*real)(unsigned, int *);
    if (!real) real = (__typeof__(real))dlsym(RTLD_NEXT, "glGetIntegerv");
    if (pname == 0x0BA2 /* VIEWPORT */ && fb_id && (render_scale > 1 || ws_off))
        for (int i = 0; i < 4; i++) v[i] = game_viewport[i];
    else if (real)
        real(pname, v);
}

void glGetFloatv(unsigned pname, float *v)
{
    static void (*real)(unsigned, float *);
    if (!real) real = (__typeof__(real))dlsym(RTLD_NEXT, "glGetFloatv");
    if (pname == 0x0BA2 && fb_id && (render_scale > 1 || ws_off))
        for (int i = 0; i < 4; i++) v[i] = (float)game_viewport[i];
    else if (real)
        real(pname, v);
}

void glGetDoublev(unsigned pname, double *v)
{
    static void (*real)(unsigned, double *);
    if (!real) real = (__typeof__(real))dlsym(RTLD_NEXT, "glGetDoublev");
    if (pname == 0x0BA2 && fb_id && (render_scale > 1 || ws_off))
        for (int i = 0; i < 4; i++) v[i] = (double)game_viewport[i];
    else if (real)
        real(pname, v);
}


/* ===================================================================== *
 *  GL_NV_register_combiners -> GLSL translation                         *
 *                                                                       *
 *  The Gaelco games shade with NVIDIA register combiners, which Mesa    *
 *  (and non-NVIDIA drivers) do not implement, so those draws lose their *
 *  texturing/effects. We model the combiner state the game sets up and  *
 *  generate an equivalent compatibility-GLSL fragment shader, bound     *
 *  around each draw while combiners are enabled. Fixed-function vertex   *
 *  processing still feeds gl_Color / gl_TexCoord[].                      *
 * ===================================================================== */
#include <stdlib.h>

#define RC_REGISTER_COMBINERS_NV 0x8522
#define RC_COMBINER0_NV          0x8550
#define RC_RGB                   0x1907
#define RC_ALPHA                 0x1906
#define RC_BLUE                  0x1905
#define RC_VARIABLE_A_NV         0x8523
#define RC_DISCARD_NV            0x8530
#define RC_NUM_GENERAL_COMBINERS_NV 0x854E
#define RC_CONSTANT_COLOR0_NV    0x852A
#define RC_CONSTANT_COLOR1_NV    0x852B
#define RC_SCALE_BY_TWO_NV       0x853E
#define RC_SCALE_BY_FOUR_NV      0x8540
#define RC_SCALE_BY_ONE_HALF_NV  0x8541
#define RC_BIAS_BY_NEG_ONE_HALF_NV 0x8542

typedef struct { unsigned input, mapping, usage; } RCin;
typedef struct {
    RCin a, b, c, d;
    unsigned abOut, cdOut, sumOut, scale, bias;
    unsigned char abDot, cdDot, mux;
} RCportion;
typedef struct { RCportion rgb, alpha; } RCstage;

static struct {
    int num;                 /* general combiner count */
    RCstage stage[8];
    RCin fin[7];             /* final combiner A..G (index by variable-A) */
    float c0[4], c1[4];      /* GL_CONSTANT_COLOR0/1 */
    float sc0[8][4], sc1[8][4]; /* per-stage constants (NV_register_combiners2) */
    int per_stage;           /* GL_PER_STAGE_CONSTANTS_NV enabled */
    unsigned cubemask;       /* units 0-3 sampling a cube map */
    int enabled;
    int dirty;
    unsigned program;        /* current GLSL program (0 = none) */
    unsigned long long sig;  /* config signature for cache invalidation */
} RC;

/* GL2.0 shader entry points (Mesa exports them even in a compat context) */
typedef unsigned (*pfn_create)(unsigned);
typedef void (*pfn_src)(unsigned, int, const char * const *, const int *);
typedef void (*pfn_u1)(unsigned);
typedef unsigned (*pfn_cp)(void);
typedef void (*pfn_att)(unsigned, unsigned);
typedef void (*pfn_use)(unsigned);
typedef int  (*pfn_loc)(unsigned, const char *);
typedef void (*pfn_u1i)(int, int);
typedef void (*pfn_u4)(int, int, const float *);
typedef void (*pfn_getiv)(unsigned, unsigned, int *);
typedef void (*pfn_getfv)(unsigned, float *);
static pfn_create p_glCreateShader;
static pfn_src    p_glShaderSource;
static pfn_u1     p_glCompileShader;
static pfn_cp     p_glCreateProgram;
static pfn_att    p_glAttachShader;
static pfn_u1     p_glLinkProgram;
static pfn_use    p_glUseProgram;
static pfn_loc    p_glGetUniformLocation;
static pfn_u1i    p_glUniform1i;
static pfn_u4     p_glUniform4fv;
static pfn_getiv  p_glGetProgramiv;
static pfn_getfv  p_glGetFloatv;
typedef void (*pfn_ilog)(unsigned, int, int*, char*);
static pfn_getiv  p_glGetShaderiv;
static pfn_ilog   p_glGetShaderInfoLog;
static int rc_gl_resolved;

static void rc_resolve(void)
{
    if (rc_gl_resolved) return;
    rc_gl_resolved = 1;
    p_glCreateShader = (pfn_create)dlsym(RTLD_NEXT, "glCreateShader");
    p_glShaderSource = (pfn_src)dlsym(RTLD_NEXT, "glShaderSource");
    p_glCompileShader = (pfn_u1)dlsym(RTLD_NEXT, "glCompileShader");
    p_glCreateProgram = (pfn_cp)dlsym(RTLD_NEXT, "glCreateProgram");
    p_glAttachShader = (pfn_att)dlsym(RTLD_NEXT, "glAttachShader");
    p_glLinkProgram = (pfn_u1)dlsym(RTLD_NEXT, "glLinkProgram");
    p_glUseProgram = (pfn_use)dlsym(RTLD_NEXT, "glUseProgram");
    p_glGetUniformLocation = (pfn_loc)dlsym(RTLD_NEXT, "glGetUniformLocation");
    p_glUniform1i = (pfn_u1i)dlsym(RTLD_NEXT, "glUniform1i");
    p_glUniform4fv = (pfn_u4)dlsym(RTLD_NEXT, "glUniform4fv");
    p_glGetProgramiv = (pfn_getiv)dlsym(RTLD_NEXT, "glGetProgramiv");
    p_glGetFloatv = (pfn_getfv)dlsym(RTLD_NEXT, "glGetFloatv");
    p_glGetShaderiv = (pfn_getiv)dlsym(RTLD_NEXT, "glGetShaderiv");
    p_glGetShaderInfoLog = (pfn_ilog)dlsym(RTLD_NEXT, "glGetShaderInfoLog");
}

/* GLSL expression for one combiner input (rgb: vec3, alpha: float). */
/* GLSL expression for one combiner register. The register file (primary,
 * secondary, textures, spares) is read-write: general stages read the values
 * as they stood at the start of the stage (r* snapshot), the final combiner
 * reads the end result. */
static void rc_src_expr(unsigned reg, int stage, char *out, size_t n)
{
    int fin = stage < 0;
    const char *p = fin ? "" : "r";
    if (!fin && RC.per_stage && (reg == 0x852A || reg == 0x852B)) {
        snprintf(out, n, "uSC%d[%d]", reg == 0x852A ? 0 : 1, stage);
        return;
    }
    switch (reg)
    {
    case 0x0000: snprintf(out, n, "vec4(0.0)"); break;                                  /* ZERO */
    case 0x852C: snprintf(out, n, "%sprim", p); break;                                  /* PRIMARY_COLOR */
    case 0x852D: snprintf(out, n, "%ssec", p); break;                                   /* SECONDARY_COLOR */
    case 0x84C0: snprintf(out, n, "%st0", p); break;                                    /* TEXTURE0 */
    case 0x84C1: snprintf(out, n, "%st1", p); break;                                    /* TEXTURE1 */
    case 0x84C2: snprintf(out, n, "%st2", p); break;                                    /* TEXTURE2 */
    case 0x84C3: snprintf(out, n, "%st3", p); break;                                    /* TEXTURE3 */
    case 0x852E: snprintf(out, n, "%sspare0", p); break;                                /* SPARE0 */
    case 0x852F: snprintf(out, n, "%sspare1", p); break;                                /* SPARE1 */
    case 0x852A: snprintf(out, n, "uConst0"); break;                                    /* CONSTANT_COLOR0 */
    case 0x852B: snprintf(out, n, "uConst1"); break;                                    /* CONSTANT_COLOR1 */
    case 0x0B60: snprintf(out, n, "vec4(1.0)"); break;                                  /* FOG (treat as disabled) */
    case 0x8532: snprintf(out, n, "vec4(clamp(spare0.rgb + sec.rgb, 0.0, 1.0), 0.0)"); break; /* SPARE0_PLUS_SECONDARY */
    case 0x8531: snprintf(out, n, "vec4(ef, 0.0)"); break;                              /* E_TIMES_F (final) */
    default:     snprintf(out, n, "vec4(0.0)"); break;
    }
}

static void rc_in_expr(const RCin *in, int alpha, int stage, char *out, size_t n)
{
    char src[96];
    rc_src_expr(in->input, stage, src, sizeof src);

    const char *sw;
    if (in->usage == RC_ALPHA)      sw = alpha ? ".a" : ".aaa";
    else if (in->usage == RC_BLUE)  sw = alpha ? ".b" : ".bbb";
    else                            sw = alpha ? ".a" : ".rgb";

    char comp[128], pos[160];
    snprintf(comp, sizeof comp, "(%s)%s", src, sw);
    snprintf(pos, sizeof pos, "max(%s, 0.0)", comp);

    /* Input mappings per NV_register_combiners: the unsigned ones clamp
     * negative values to zero first. */
    switch (in->mapping)
    {
    case 0x8537: snprintf(out, n, "(1.0 - min(%s, 1.0))", pos); break;  /* UNSIGNED_INVERT */
    case 0x8538: snprintf(out, n, "(2.0*%s - 1.0)", pos); break;        /* EXPAND_NORMAL */
    case 0x8539: snprintf(out, n, "(1.0 - 2.0*%s)", pos); break;        /* EXPAND_NEGATE */
    case 0x853A: snprintf(out, n, "(%s - 0.5)", pos); break;            /* HALF_BIAS_NORMAL */
    case 0x853B: snprintf(out, n, "(0.5 - %s)", pos); break;            /* HALF_BIAS_NEGATE */
    case 0x853C: snprintf(out, n, "%s", comp); break;                   /* SIGNED_IDENTITY */
    case 0x853D: snprintf(out, n, "(-%s)", comp); break;                /* SIGNED_NEGATE */
    case 0x8536: /* UNSIGNED_IDENTITY */
    default:     snprintf(out, n, "%s", pos); break;
    }
}

static const char *rc_reg_var(unsigned out)
{
    switch (out)
    {
    case 0x852E: return "spare0";
    case 0x852F: return "spare1";
    case 0x852C: return "prim";
    case 0x852D: return "sec";
    case 0x84C0: return "t0";
    case 0x84C1: return "t1";
    case 0x84C2: return "t2";
    case 0x84C3: return "t3";
    default:     return NULL; /* DISCARD or unknown */
    }
}

/* Output scale and bias: bias is applied before the scale. */
static void rc_scale_bias(const char *x, unsigned scale, unsigned bias, char *buf, size_t n)
{
    const char *s = "";
    if (scale == RC_SCALE_BY_TWO_NV) s = " * 2.0";
    else if (scale == RC_SCALE_BY_FOUR_NV) s = " * 4.0";
    else if (scale == RC_SCALE_BY_ONE_HALF_NV) s = " * 0.5";
    if (bias == RC_BIAS_BY_NEG_ONE_HALF_NV) snprintf(buf, n, "((%s) - 0.5)%s", x, s);
    else snprintf(buf, n, "(%s)%s", x, s);
}

/* Compute one portion into stage-local temporaries (AB/CD named per portion). */
static void rc_emit_portion(char *g, size_t n, const RCportion *p, int alpha, int stage)
{
    char ea[160], eb[160], ec[160], ed[160];
    const char *ty = alpha ? "float" : "vec3";
    const char *k = alpha ? "a" : "c";
    rc_in_expr(&p->a, alpha, stage, ea, sizeof ea);
    rc_in_expr(&p->b, alpha, stage, eb, sizeof eb);
    rc_in_expr(&p->c, alpha, stage, ec, sizeof ec);
    rc_in_expr(&p->d, alpha, stage, ed, sizeof ed);

    char line[900];
    if (!alpha && p->abDot)
        snprintf(line, sizeof line, "    %s AB%s = %s(dot(%s, %s));\n", ty, k, ty, ea, eb);
    else
        snprintf(line, sizeof line, "    %s AB%s = %s * %s;\n", ty, k, ea, eb);
    strncat(g, line, n - strlen(g) - 1);
    if (!alpha && p->cdDot)
        snprintf(line, sizeof line, "    %s CD%s = %s(dot(%s, %s));\n", ty, k, ty, ec, ed);
    else
        snprintf(line, sizeof line, "    %s CD%s = %s * %s;\n", ty, k, ec, ed);
    strncat(g, line, n - strlen(g) - 1);
}

/* Write one portion's outputs back to the register file. */
static void rc_store_portion(char *g, size_t n, const RCportion *p, int alpha)
{
    const char *sw = alpha ? ".a" : ".rgb";
    const char *k = alpha ? "a" : "c";
    const char *lo = alpha ? "-1.0" : "vec3(-1.0)", *hi = alpha ? "1.0" : "vec3(1.0)";
    char x[96], sb[160], line[400];
    const char *vab = rc_reg_var(p->abOut);
    const char *vcd = rc_reg_var(p->cdOut);
    const char *vsum = rc_reg_var(p->sumOut);
    if (vab) {
        snprintf(x, sizeof x, "AB%s", k); rc_scale_bias(x, p->scale, p->bias, sb, sizeof sb);
        snprintf(line, sizeof line, "    %s%s = clamp(%s, %s, %s);\n", vab, sw, sb, lo, hi); strncat(g, line, n-strlen(g)-1);
    }
    if (vcd) {
        snprintf(x, sizeof x, "CD%s", k); rc_scale_bias(x, p->scale, p->bias, sb, sizeof sb);
        snprintf(line, sizeof line, "    %s%s = clamp(%s, %s, %s);\n", vcd, sw, sb, lo, hi); strncat(g, line, n-strlen(g)-1);
    }
    if (vsum) {
        if (p->mux) snprintf(x, sizeof x, "((rspare0.a >= 0.5) ? CD%s : AB%s)", k, k);
        else        snprintf(x, sizeof x, "(AB%s + CD%s)", k, k);
        rc_scale_bias(x, p->scale, p->bias, sb, sizeof sb);
        snprintf(line, sizeof line, "    %s%s = clamp(%s, %s, %s);\n", vsum, sw, sb, lo, hi); strncat(g, line, n-strlen(g)-1);
    }
}

static void rc_gen_shader(char *g, size_t n)
{
    char line[256];
    g[0] = 0;
    strncat(g, "#version 120\n", n - 1);
    for (int u = 0; u < 4; u++) {
        snprintf(line, sizeof line, "uniform %s uTex%d;\n", (RC.cubemask >> u) & 1 ? "samplerCube" : "sampler2D", u);
        strncat(g, line, n - strlen(g) - 1);
    }
    strncat(g,
        "uniform vec4 uConst0;\n"
        "uniform vec4 uConst1;\n"
        "uniform vec4 uSC0[8];\n"
        "uniform vec4 uSC1[8];\n"
        "void main() {\n"
        "  vec4 spare0 = vec4(0.0), spare1 = vec4(0.0);\n"
        "  vec4 prim = gl_Color, sec = gl_SecondaryColor;\n", n - strlen(g) - 1);
    for (int u = 0; u < 4; u++) {
        if ((RC.cubemask >> u) & 1)
            snprintf(line, sizeof line, "  vec4 t%d = textureCube(uTex%d, gl_TexCoord[%d].stp);\n", u, u, u);
        else
            snprintf(line, sizeof line, "  vec4 t%d = texture2D(uTex%d, gl_TexCoord[%d].st);\n", u, u, u);
        strncat(g, line, n - strlen(g) - 1);
    }

    for (int i = 0; i < RC.num && i < 8; i++)
    {
        strncat(g, "  { vec4 rspare0 = spare0, rspare1 = spare1, rprim = prim, rsec = sec,"
                   " rt0 = t0, rt1 = t1, rt2 = t2, rt3 = t3;\n", n - strlen(g) - 1);
        rc_emit_portion(g, n, &RC.stage[i].rgb, 0, i);
        rc_emit_portion(g, n, &RC.stage[i].alpha, 1, i);
        rc_store_portion(g, n, &RC.stage[i].rgb, 0);
        rc_store_portion(g, n, &RC.stage[i].alpha, 1);
        strncat(g, "  }\n", n - strlen(g) - 1);
    }

    /* Final combiner: RGB = A*B + (1-A)*C + D, alpha = G. */
    char fa[200], fb[200], fc[200], fd[200], fe[200], ff[200], fg[200];
    rc_in_expr(&RC.fin[4], 0, -1, fe, sizeof fe); /* E */
    rc_in_expr(&RC.fin[5], 0, -1, ff, sizeof ff); /* F */
    rc_in_expr(&RC.fin[0], 0, -1, fa, sizeof fa); /* A */
    rc_in_expr(&RC.fin[1], 0, -1, fb, sizeof fb); /* B */
    rc_in_expr(&RC.fin[2], 0, -1, fc, sizeof fc); /* C */
    rc_in_expr(&RC.fin[3], 0, -1, fd, sizeof fd); /* D */
    rc_in_expr(&RC.fin[6], 1, -1, fg, sizeof fg); /* G (alpha) */

    char fin[2400];
    snprintf(fin, sizeof fin,
        "  vec3 ef = clamp((%s) * (%s), 0.0, 1.0);\n"
        "  vec3 fA = %s, fB = %s, fC = %s, fD = %s;\n"
        "  vec3 rgb = fA * fB + (vec3(1.0) - fA) * fC + fD;\n"
        "  float a = %s;\n"
        "  gl_FragColor = vec4(clamp(rgb, 0.0, 1.0), clamp(a, 0.0, 1.0));\n"
        "}\n",
        fe, ff, fa, fb, fc, fd, fg);
    strncat(g, fin, n - strlen(g) - 1);
}

#define RC_CACHE 128
static struct { unsigned long long sig; unsigned prog; int lT0, lT1, lT2, lT3, lC0, lC1, lSC0, lSC1, lUC; } rc_cache[RC_CACHE];
static int rc_cache_n;
static int rc_cur = -1;
static int rc_prog_bound = 0;           /* a combiner program is currently bound */

/* ==================================================================== *
 *  GL_NV_vertex_program -> GLSL translation                            *
 *  The games transform and bump-light their 3D geometry with NV vertex *
 *  programs (!!VP1.0).  Mesa has no such extension, so without this the *
 *  geometry is left untransformed (pushed off-screen = black) and the  *
 *  per-vertex TBN vectors the combiner shader needs are never made.    *
 *  Translate the VP1.0 instruction stream to a GLSL vertex shader and  *
 *  link it with the combiner fragment shader.                          *
 * ==================================================================== */
#define VP_MAXPROG 64
#define VP_NCONST  128
typedef struct { unsigned id, target; char *src; int glsl_ok; char glsl[16000]; } VPprog;
static VPprog vp_prog[VP_MAXPROG];
static int vp_nprog;
static int vp_cur = -1;                 /* index of bound program, -1 none */
static int vp_on  = 0;                  /* GL_VERTEX_PROGRAM_NV enabled */
static float vp_c[VP_NCONST][4];        /* program parameters c[n] */
static struct { int addr; unsigned matrix, xform; } vp_track[16];
static int vp_ntrack;

static VPprog *vp_by_id(unsigned id)
{
    for (int i = 0; i < vp_nprog; i++) if (vp_prog[i].id == id) return &vp_prog[i];
    return NULL;
}

/* one source operand -> GLSL vec4 rvalue (keeps sign + swizzle) */
static void vp_read(const char *tok, char *out, size_t n)
{
    int neg = 0;
    while (*tok == ' ' || *tok == '\t') tok++;
    if (*tok == '-') { neg = 1; tok++; }
    else if (*tok == '+') tok++;
    char reg[64] = ""; int bi = 0; const char *p = tok;
    while (*p && *p != '.' && *p != ' ' && *p != '\t' && bi < 63) reg[bi++] = *p++;
    reg[bi] = 0;
    char swz[8] = "";
    if (*p == '.') { p++; int si = 0; while ((*p=='x'||*p=='y'||*p=='z'||*p=='w') && si < 7) swz[si++] = *p++; swz[si] = 0; }
    /* NV source swizzle with a single component means replicate to all four,
     * keeping the operand a vec4 so later swizzles/masks stay legal GLSL. */
    if (swz[0] && !swz[1]) { char c0 = swz[0]; swz[1] = swz[2] = swz[3] = c0; swz[4] = 0; }
    const char *g = "vec4(0.0)"; char gb[64];
    if (reg[0] == 'v' && reg[1] == '[') {
        char nm[16]; int k = 0; const char *nmp = reg + 2;
        while (nmp[k] && nmp[k] != ']' && k < 15) { nm[k] = nmp[k]; k++; } nm[k] = 0;
        /* Named or numbered (NV aliasing: 0 pos, 1 weight, 2 normal, 3/4
         * colours, 5 fog, 8-15 texcoords). */
        int an = -1;
        if (nm[0] >= '0' && nm[0] <= '9') an = atoi(nm);
        if      (!strcmp(nm,"OPOS")||an==0) g = "gl_Vertex";
        else if (!strcmp(nm,"NRML")||an==2) g = "vec4(gl_Normal,0.0)";
        else if (!strcmp(nm,"COL0")||an==3) g = "gl_Color";
        else if (!strcmp(nm,"COL1")||an==4) g = "gl_SecondaryColor";
        else if (!strcmp(nm,"FOGC")||an==5) g = "vec4(gl_FogCoord)";
        else if (!strncmp(nm,"TEX",3)) { snprintf(gb,sizeof gb,"gl_MultiTexCoord%d",atoi(nm+3)); g = gb; }
        else if (an >= 8 && an <= 15) { snprintf(gb,sizeof gb,"gl_MultiTexCoord%d",an-8); g = gb; }
    } else if (reg[0] == 'c' && reg[1] == '[') {
        int idx = atoi(reg + 2); if (idx < 0) idx = 0; if (idx >= VP_NCONST) idx = VP_NCONST-1;
        snprintf(gb,sizeof gb,"uC[%d]",idx); g = gb;
    } else if ((reg[0]=='R'||reg[0]=='r') && reg[1]>='0' && reg[1]<='9') {
        snprintf(gb,sizeof gb,"r%d",atoi(reg+1)); g = gb;
    }
    char tmp[96];
    if (swz[0]) snprintf(tmp,sizeof tmp,"(%s).%s",g,swz); else snprintf(tmp,sizeof tmp,"%s",g);
    if (neg) snprintf(out,n,"(-%s)",tmp); else snprintf(out,n,"%s",tmp);
}

/* destination operand -> GLSL lvalue base + write mask */
static int vp_dst(const char *tok, char *lval, size_t ln, char *mask, size_t mn)
{
    while (*tok == ' ' || *tok == '\t') tok++;
    char reg[64] = ""; int bi = 0; const char *p = tok;
    while (*p && *p != '.' && *p != ' ' && *p != '\t' && bi < 63) reg[bi++] = *p++;
    reg[bi] = 0;
    mask[0] = 0;
    if (*p == '.') { p++; int si = 0; while ((*p=='x'||*p=='y'||*p=='z'||*p=='w') && si < (int)mn-1) mask[si++] = *p++; mask[si] = 0; }
    const char *g = NULL; char gb[64]; int fog = 0;
    if (reg[0] == 'o' && reg[1] == '[') {
        char nm[16]; int k = 0; const char *nmp = reg + 2;
        while (nmp[k] && nmp[k] != ']' && k < 15) { nm[k] = nmp[k]; k++; } nm[k] = 0;
        if      (!strcmp(nm,"HPOS")) g = "gl_Position";
        else if (!strcmp(nm,"COL0")) g = "gl_FrontColor";
        else if (!strcmp(nm,"COL1")) g = "gl_FrontSecondaryColor";
        else if (!strcmp(nm,"BFC0")) g = "gl_BackColor";
        else if (!strcmp(nm,"BFC1")) g = "gl_BackSecondaryColor";
        else if (!strcmp(nm,"FOGC")) { g = "oFog"; fog = 1; }
        else if (!strcmp(nm,"PSIZ")) g = "gl_PointSize";
        else if (!strncmp(nm,"TEX",3)) { snprintf(gb,sizeof gb,"gl_TexCoord[%d]",atoi(nm+3)); g = gb; }
    } else if ((reg[0]=='R'||reg[0]=='r') && reg[1]>='0' && reg[1]<='9') {
        snprintf(gb,sizeof gb,"r%d",atoi(reg+1)); g = gb;
    }
    if (!g) { lval[0] = 0; return 0; }
    snprintf(lval,ln,"%s",g);
    return fog;
}

static int vp_is_mvp_const(int idx)
{
    for (int t = 0; t < vp_ntrack; t++)
        if (vp_track[t].matrix == 0x8629 /* GL_MODELVIEW_PROJECTION_NV */ &&
            idx >= vp_track[t].addr && idx < vp_track[t].addr + 4) return 1;
    return 0;
}

/* Translate one VP1.0 program text into p->glsl. */
static void vp_translate(VPprog *p)
{
    p->glsl_ok = 0;
    if (!p->src) return;
    char *g = p->glsl; size_t gn = sizeof p->glsl; int off = 0;
    off += snprintf(g+off, gn-off, "#version 120\nuniform vec4 uC[%d];\n", VP_NCONST);
    off += snprintf(g+off, gn-off,
        "vec4 vlit(vec4 s) { float e = clamp(s.w, -128.0, 128.0); float sp = max(s.y, 0.0);\n"
        "  float spec = sp > 0.0 ? pow(sp, e) : (e == 0.0 ? 1.0 : 0.0);\n"
        "  return vec4(1.0, max(s.x, 0.0), s.x > 0.0 ? spec : 0.0, 1.0); }\n"
        /* NV_vertex_program: x * 0 = 0 even for infinite or NaN x */
        "float m1(float a, float b) { return (a == 0.0 || b == 0.0) ? 0.0 : a * b; }\n"
        "vec4 vm(vec4 a, vec4 b) { return vec4(m1(a.x, b.x), m1(a.y, b.y), m1(a.z, b.z), m1(a.w, b.w)); }\n"
        "float d3(vec4 a, vec4 b) { vec4 p = vm(a, b); return p.x + p.y + p.z; }\n"
        "float d4(vec4 a, vec4 b) { vec4 p = vm(a, b); return p.x + p.y + p.z + p.w; }\n"
        "void main() {\n");
    off += snprintf(g+off, gn-off, "  vec4 r0=vec4(0.),r1=vec4(0.),r2=vec4(0.),r3=vec4(0.),r4=vec4(0.),r5=vec4(0.),r6=vec4(0.),r7=vec4(0.);\n");
    off += snprintf(g+off, gn-off, "  vec4 r8=vec4(0.),r9=vec4(0.),r10=vec4(0.),r11=vec4(0.),r12=vec4(0.),r13=vec4(0.),r14=vec4(0.),r15=vec4(0.);\n");
    off += snprintf(g+off, gn-off, "  vec4 oFog=vec4(0.);\n");
    /* NV result registers start as (0,0,0,1); unwritten GLSL outputs are undefined */
    off += snprintf(g+off, gn-off,
        "  gl_FrontColor=vec4(0.,0.,0.,1.); gl_FrontSecondaryColor=vec4(0.,0.,0.,1.);\n"
        "  gl_BackColor=vec4(0.,0.,0.,1.); gl_BackSecondaryColor=vec4(0.,0.,0.,1.);\n"
        "  gl_TexCoord[0]=vec4(0.,0.,0.,1.); gl_TexCoord[1]=vec4(0.,0.,0.,1.);\n"
        "  gl_TexCoord[2]=vec4(0.,0.,0.,1.); gl_TexCoord[3]=vec4(0.,0.,0.,1.);\n");
    /* Skip the "!!VP1.0" / "!!VP1.1" / "!!VP2.0" header; the first opcode
     * follows it with no separator. */
    const char *s = strstr(p->src, "!!"); s = s ? s + 2 : p->src;
    while ((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z')) s++;
    while (*s >= '0' && *s <= '9') s++;
    if (*s == '.') { s++; if (*s >= '0' && *s <= '9') s++; }
    char work[12000]; int wi = 0;
    for (const char *q = s; *q && wi < (int)sizeof work - 1; q++) {
        if (!strncmp(q,"END",3)) break;
        char c = *q; if (c=='\n'||c=='\t'||c=='\r') c = ' ';
        work[wi++] = c;
    }
    work[wi] = 0;
    int used_fog = 0, did_hpos = 0;
    char *stmt = work;
    while (stmt && *stmt) {
        char *semi = strchr(stmt, ';');
        if (semi) *semi = 0;
        char line[512]; snprintf(line,sizeof line,"%s",stmt);
        if (semi) stmt = semi + 1; else stmt = NULL;
        char *t = line; while (*t==' ') t++;
        if (!*t) continue;
        char opc[16]; int oi = 0; while (*t && *t!=' ' && oi<15) opc[oi++] = *t++; opc[oi] = 0;
        if (!opc[0] || !strcmp(opc, "OPTION")) continue;
        char *ops[4] = {0,0,0,0}; int no = 0;
        char *cur = t;
        while (no < 4) { while (*cur==' ') cur++; if (!*cur) break; ops[no++] = cur; char *cm = strchr(cur,','); if (!cm) break; *cm = 0; cur = cm + 1; }
        if (no < 1) continue;
        char lval[48], mask[8];
        if (vp_dst(ops[0], lval, sizeof lval, mask, sizeof mask)) used_fog = 1;
        if (!lval[0]) continue;
        /* o[HPOS] = DP4(v[OPOS], tracked MVP): do the transform at driver
         * precision (modelview then projection) to avoid catastrophic float
         * cancellation when world coordinates are large. */
        if (!strcmp(opc, "DP4") && strstr(ops[0], "HPOS") && no >= 3 && strstr(ops[1], "OPOS"))
        {
            const char *cb = strchr(ops[2], '[');
            int ci = cb ? atoi(cb + 1) : -1;
            if (ci >= 0 && vp_is_mvp_const(ci))
            {
                if (!did_hpos) { off += snprintf(g+off, gn-off, "  gl_Position = ftransform();\n"); did_hpos = 1; }
                continue;
            }
        }
        char a[96]="vec4(0.0)", b[96]="vec4(0.0)", c[96]="vec4(0.0)";
        if (no > 1) vp_read(ops[1], a, sizeof a);
        if (no > 2) vp_read(ops[2], b, sizeof b);
        if (no > 3) vp_read(ops[3], c, sizeof c);
        char rhs[320];
        if      (!strcmp(opc,"MOV")) snprintf(rhs,sizeof rhs,"%s",a);
        else if (!strcmp(opc,"ADD")) snprintf(rhs,sizeof rhs,"(%s + %s)",a,b);
        else if (!strcmp(opc,"SUB")) snprintf(rhs,sizeof rhs,"(%s - %s)",a,b);
        else if (!strcmp(opc,"MUL")) snprintf(rhs,sizeof rhs,"vm(%s, %s)",a,b);
        else if (!strcmp(opc,"MAD")) snprintf(rhs,sizeof rhs,"(vm(%s, %s) + %s)",a,b,c);
        else if (!strcmp(opc,"DP3")) snprintf(rhs,sizeof rhs,"vec4(d3(%s, %s))",a,b);
        else if (!strcmp(opc,"DP4")) snprintf(rhs,sizeof rhs,"vec4(d4(%s, %s))",a,b);
        else if (!strcmp(opc,"DPH")) snprintf(rhs,sizeof rhs,"vec4(d4(vec4((%s).xyz,1.0), %s))",a,b);
        else if (!strcmp(opc,"RSQ")) snprintf(rhs,sizeof rhs,"vec4(inversesqrt(abs((%s).x)))",a);
        else if (!strcmp(opc,"RCP")) snprintf(rhs,sizeof rhs,"vec4(1.0/(%s).x)",a);
        else if (!strcmp(opc,"MIN")) snprintf(rhs,sizeof rhs,"min(%s, %s)",a,b);
        else if (!strcmp(opc,"MAX")) snprintf(rhs,sizeof rhs,"max(%s, %s)",a,b);
        else if (!strcmp(opc,"SGE")) snprintf(rhs,sizeof rhs,"vec4(greaterThanEqual(%s, %s))",a,b);
        else if (!strcmp(opc,"SLT")) snprintf(rhs,sizeof rhs,"vec4(lessThan(%s, %s))",a,b);
        else if (!strcmp(opc,"SGT")) snprintf(rhs,sizeof rhs,"vec4(greaterThan(%s, %s))",a,b);
        else if (!strcmp(opc,"SLE")) snprintf(rhs,sizeof rhs,"vec4(lessThanEqual(%s, %s))",a,b);
        else if (!strcmp(opc,"SEQ")) snprintf(rhs,sizeof rhs,"vec4(equal(%s, %s))",a,b);
        else if (!strcmp(opc,"SNE")) snprintf(rhs,sizeof rhs,"vec4(notEqual(%s, %s))",a,b);
        else if (!strcmp(opc,"LIT")) snprintf(rhs,sizeof rhs,"vlit(%s)",a);
        else if (!strcmp(opc,"RCC")) snprintf(rhs,sizeof rhs,"vec4(clamp(1.0/(%s).x, -1.884467e19, 1.884467e19))",a);
        else if (!strcmp(opc,"EX2")) snprintf(rhs,sizeof rhs,"vec4(exp2((%s).x))",a);
        else if (!strcmp(opc,"LG2")) snprintf(rhs,sizeof rhs,"vec4(log2((%s).x))",a);
        else if (!strcmp(opc,"ABS")) snprintf(rhs,sizeof rhs,"abs(%s)",a);
        else if (!strcmp(opc,"FLR")) snprintf(rhs,sizeof rhs,"floor(%s)",a);
        else if (!strcmp(opc,"FRC")) snprintf(rhs,sizeof rhs,"fract(%s)",a);
        else if (!strcmp(opc,"EXP")) snprintf(rhs,sizeof rhs,"vec4(exp2((%s).x))",a);
        else if (!strcmp(opc,"LOG")) snprintf(rhs,sizeof rhs,"vec4(log2((%s).x))",a);
        else continue; /* unsupported op: skip */
        if (mask[0]) off += snprintf(g+off, gn-off, "  %s.%s = (%s).%s;\n", lval, mask, rhs, mask);
        else         off += snprintf(g+off, gn-off, "  %s = %s;\n", lval, rhs);
        if (off > (int)gn - 400) break;
    }
    if (used_fog) off += snprintf(g+off, gn-off, "  gl_FogFragCoord = oFog.x;\n");
    off += snprintf(g+off, gn-off, "}\n");
    p->glsl_ok = (off < (int)gn - 2);
}

/* General 4x4 inverse (column-major); a singular matrix leaves identity. */
static void mat4_inverse(const float *m, float *o)
{
    double inv[16], det;
    inv[0] = m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4] = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8] = m[4]*m[9]*m[15] - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14] + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    inv[1] = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5] = m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9] = -m[0]*m[9]*m[15] + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] = m[0]*m[9]*m[14] - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    inv[2] = m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
    inv[6] = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
    inv[10] = m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];
    inv[3] = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
    inv[7] = m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9] + m[4]*m[1]*m[11] - m[4]*m[3]*m[9] - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
    inv[15] = m[0]*m[5]*m[10] - m[0]*m[6]*m[9] - m[4]*m[1]*m[10] + m[4]*m[2]*m[9] + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];
    det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    for (int i = 0; i < 16; i++) o[i] = (i % 5 == 0) ? 1.0f : 0.0f;
    if (det == 0.0) return;
    for (int i = 0; i < 16; i++) o[i] = (float)(inv[i] / det);
}

/* Refresh tracked-matrix constants from the live GL matrix stack. */
static void vp_update_tracked(void)
{
    if (!p_glGetFloatv || !vp_ntrack) return;
    float mv[16], pr[16], mvp[16];
    p_glGetFloatv(0x0BA6 /*GL_MODELVIEW_MATRIX*/, mv);
    p_glGetFloatv(0x0BA7 /*GL_PROJECTION_MATRIX*/, pr);
    for (int col = 0; col < 4; col++)
        for (int row = 0; row < 4; row++) {
            float sum = 0; for (int k = 0; k < 4; k++) sum += pr[k*4+row] * mv[col*4+k];
            mvp[col*4+row] = sum;
        }
    for (int t = 0; t < vp_ntrack; t++) {
        float *M = mvp, tx[16], inv[16];
        if (vp_track[t].matrix == 0x1700) M = mv;       /* GL_MODELVIEW */
        else if (vp_track[t].matrix == 0x1701) M = pr;  /* GL_PROJECTION */
        else if (vp_track[t].matrix == 0x1702) { p_glGetFloatv(0x0BA8 /*GL_TEXTURE_MATRIX*/, tx); M = tx; }
        if (vp_track[t].xform == 0x862B || vp_track[t].xform == 0x862D) { mat4_inverse(M, inv); M = inv; } /* INVERSE(_TRANSPOSE) */
        int a = vp_track[t].addr;
        int transpose = (vp_track[t].xform == 0x862C || vp_track[t].xform == 0x862D);
        for (int i = 0; i < 4 && a+i < VP_NCONST; i++) {
            if (!transpose) { vp_c[a+i][0]=M[i]; vp_c[a+i][1]=M[4+i]; vp_c[a+i][2]=M[8+i]; vp_c[a+i][3]=M[12+i]; }
            else            { vp_c[a+i][0]=M[i*4]; vp_c[a+i][1]=M[i*4+1]; vp_c[a+i][2]=M[i*4+2]; vp_c[a+i][3]=M[i*4+3]; }
        }
    }
}


static unsigned long long rc_signature(void)
{
    unsigned long long h = 1469598103934665603ULL;
#define RCH(x) do { h ^= (unsigned long long)(x); h *= 1099511628211ULL; } while (0)
    RCH(RC.num);
    for (int i = 0; i < RC.num && i < 8; i++)
    {
        RCportion *pp[2] = { &RC.stage[i].rgb, &RC.stage[i].alpha };
        for (int k = 0; k < 2; k++)
        {
            RCportion *p = pp[k];
            RCin *in[4] = { &p->a, &p->b, &p->c, &p->d };
            for (int j = 0; j < 4; j++) { RCH(in[j]->input); RCH(in[j]->mapping); RCH(in[j]->usage); }
            RCH(p->abOut); RCH(p->cdOut); RCH(p->sumOut); RCH(p->scale); RCH(p->bias);
            RCH(p->abDot); RCH(p->cdDot); RCH(p->mux);
        }
    }
    for (int i = 0; i < 7; i++) { RCH(RC.fin[i].input); RCH(RC.fin[i].mapping); RCH(RC.fin[i].usage); }
    RCH(RC.per_stage);
    RCH(RC.cubemask);
    RCH(vp_on);
    if (vp_on && vp_cur >= 0) RCH(vp_prog[vp_cur].id + 1); else RCH(0);
#undef RCH
    return h;
}

/* Compile (or reuse a cached) program for the current combiner config and make
 * it current. Only ever compiles once per distinct config. */
static void rc_select(void)
{
    rc_resolve();
    if (!p_glCreateShader || !p_glCreateProgram) { RC.dirty = 0; return; }

    unsigned long long sig = rc_signature();
    for (int i = 0; i < rc_cache_n; i++)
    {
        if (rc_cache[i].sig == sig) { rc_cur = i; RC.dirty = 0; return; }
    }

    static char src[32000];
    rc_gen_shader(src, sizeof src);

    unsigned fs = p_glCreateShader(0x8B30 /* GL_FRAGMENT_SHADER */);
    const char *sp = src;
    p_glShaderSource(fs, 1, &sp, NULL);
    p_glCompileShader(fs);
    unsigned prog = p_glCreateProgram();
    p_glAttachShader(prog, fs);
    int vs_used = 0;
    if (vp_on && vp_cur >= 0 && p_glCreateShader) {
        VPprog *vpp = &vp_prog[vp_cur];
        if (!vpp->glsl_ok) vp_translate(vpp);
        if (vpp->glsl_ok) {
            unsigned vs = p_glCreateShader(0x8B31 /* GL_VERTEX_SHADER */);
            const char *vsp = vpp->glsl;
            p_glShaderSource(vs, 1, &vsp, NULL);
            p_glCompileShader(vs);
            p_glAttachShader(prog, vs);
            vs_used = 1;
        }
    }
    p_glLinkProgram(prog);
    (void)vs_used;

    int ok = 0;
    p_glGetProgramiv(prog, 0x8B82 /* GL_LINK_STATUS */, &ok);
    RC.dirty = 0;
    if (!ok)
    {
        static int warned = 0;
        if (!warned) { warned = 1; fprintf(stderr, "[rc] shader link failed\n"); }
        rc_cur = -1;
        return;
    }

    if (rc_cache_n < RC_CACHE)
    {
        int i = rc_cache_n++;
        rc_cache[i].sig = sig;
        rc_cache[i].prog = prog;
        rc_cache[i].lT0 = p_glGetUniformLocation(prog, "uTex0");
        rc_cache[i].lT1 = p_glGetUniformLocation(prog, "uTex1");
        rc_cache[i].lT2 = p_glGetUniformLocation(prog, "uTex2");
        rc_cache[i].lT3 = p_glGetUniformLocation(prog, "uTex3");
        rc_cache[i].lC0 = p_glGetUniformLocation(prog, "uConst0");
        rc_cache[i].lC1 = p_glGetUniformLocation(prog, "uConst1");
        rc_cache[i].lSC0 = p_glGetUniformLocation(prog, "uSC0");
        rc_cache[i].lSC1 = p_glGetUniformLocation(prog, "uSC1");
        rc_cache[i].lUC = p_glGetUniformLocation(prog, "uC");
        rc_cur = i;
    }
    else
    {
        rc_cur = -1;
    }
}

/* A combiner may read a texture unit the game left without a texture bound. On
 * the NV hardware that reads texture object 0, which is white; Mesa instead
 * returns black for the incomplete unit and darkens the result (e.g. the title
 * logo). Bind a 1x1 white texture to any empty unit the combiners can sample. */
static unsigned rc_white_tex;
static void rc_ensure_white_units(void)
{
    static void (*p_gen)(int,unsigned*); static void (*p_bind)(unsigned,unsigned);
    static void (*p_act)(unsigned);
    static void (*p_teximg)(unsigned,int,int,int,int,int,unsigned,unsigned,const void*);
    static void (*p_getiv)(unsigned,int*); static void (*p_parami)(unsigned,unsigned,int);
    static int tried;
    if (!tried) { tried = 1;
        p_gen=(void(*)(int,unsigned*))dlsym(RTLD_NEXT,"glGenTextures");
        p_bind=(void(*)(unsigned,unsigned))dlsym(RTLD_NEXT,"glBindTexture");
        p_act=(void(*)(unsigned))dlsym(RTLD_NEXT,"glActiveTexture");
        p_teximg=(void(*)(unsigned,int,int,int,int,int,unsigned,unsigned,const void*))dlsym(RTLD_NEXT,"glTexImage2D");
        p_getiv=(void(*)(unsigned,int*))dlsym(RTLD_NEXT,"glGetIntegerv");
        p_parami=(void(*)(unsigned,unsigned,int))dlsym(RTLD_NEXT,"glTexParameteri");
    }
    if (!p_gen||!p_bind||!p_act||!p_teximg||!p_getiv||!p_parami) return;
    int cur=0x84C0; p_getiv(0x84E0,&cur);
    if (!rc_white_tex) {
        unsigned char px[4]={255,255,255,255};
        p_gen(1,&rc_white_tex);
        p_act(0x84C1); p_bind(0x0DE1,rc_white_tex);
        p_teximg(0x0DE1,0,0x8058,1,1,0,0x1908,0x1401,px);
        p_parami(0x0DE1,0x2801/*MIN_FILTER*/,0x2601/*LINEAR*/);
        p_parami(0x0DE1,0x2800/*MAG_FILTER*/,0x2601);
    }
    for (unsigned u=1; u<=3; u++) { p_act(0x84C0+u); int b=0; p_getiv(0x8069,&b); if (b==0) p_bind(0x0DE1,rc_white_tex); }
    p_act(cur);
}

/* Units whose cube-map target is enabled (it takes precedence over 2D): the
 * normalisation cube map for bump lighting and the reflection maps. */
static unsigned rc_cube_units(void)
{
    static void (*p_act)(unsigned); static void (*p_getiv)(unsigned,int*); static unsigned char (*p_isen)(unsigned);
    if (!p_act) p_act = (void(*)(unsigned))dlsym(RTLD_NEXT,"glActiveTexture");
    if (!p_getiv) p_getiv = (void(*)(unsigned,int*))dlsym(RTLD_NEXT,"glGetIntegerv");
    if (!p_isen) p_isen = (unsigned char(*)(unsigned))dlsym(RTLD_NEXT,"glIsEnabled");
    if (!p_act || !p_getiv || !p_isen) return 0;
    int cur = 0x84C0; p_getiv(0x84E0 /* ACTIVE_TEXTURE */, &cur);
    unsigned m = 0;
    for (unsigned u = 0; u < 4; u++) { p_act(0x84C0 + u); if (p_isen(0x8513 /* TEXTURE_CUBE_MAP */)) m |= 1u << u; }
    p_act((unsigned)cur);
    return m;
}

static void rc_bind(void)
{
    if (nv_native) return;
    if (!RC.enabled)
    {
        /* Combiners off = Mesa's own fixed-function pipeline. */
        if (rc_prog_bound && p_glUseProgram) { p_glUseProgram(0); rc_prog_bound = 0; }
        return;
    }
    unsigned cm = rc_cube_units();
    if (cm != RC.cubemask) { RC.cubemask = cm; RC.dirty = 1; }
    if (RC.dirty || rc_cur < 0) rc_select();
    if (rc_cur < 0 || !p_glUseProgram) return;
    rc_ensure_white_units();
    p_glUseProgram(rc_cache[rc_cur].prog);
    rc_prog_bound = 1;
    if (rc_cache[rc_cur].lT0 >= 0) p_glUniform1i(rc_cache[rc_cur].lT0, 0);
    if (rc_cache[rc_cur].lT1 >= 0) p_glUniform1i(rc_cache[rc_cur].lT1, 1);
    if (rc_cache[rc_cur].lT2 >= 0) p_glUniform1i(rc_cache[rc_cur].lT2, 2);
    if (rc_cache[rc_cur].lT3 >= 0) p_glUniform1i(rc_cache[rc_cur].lT3, 3);
    if (rc_cache[rc_cur].lC0 >= 0) p_glUniform4fv(rc_cache[rc_cur].lC0, 1, RC.c0);
    if (rc_cache[rc_cur].lC1 >= 0) p_glUniform4fv(rc_cache[rc_cur].lC1, 1, RC.c1);
    if (rc_cache[rc_cur].lSC0 >= 0) p_glUniform4fv(rc_cache[rc_cur].lSC0, 8, &RC.sc0[0][0]);
    if (rc_cache[rc_cur].lSC1 >= 0) p_glUniform4fv(rc_cache[rc_cur].lSC1, 8, &RC.sc1[0][0]);
    if (rc_cache[rc_cur].lUC >= 0) { vp_update_tracked();
        p_glUniform4fv(rc_cache[rc_cur].lUC, VP_NCONST, &vp_c[0][0]); }
}

/* ---- intercepted NV combiner entry points (populate the model) ---- */
static int rc_inited;
static void rc_init_defaults(void)
{
    if (rc_inited) return;
    rc_inited = 1;
    RC.fin[0].input = 0x0B60; RC.fin[0].mapping = 0x8536; RC.fin[0].usage = 0x1907; /* A = FOG(=1) */
    RC.fin[1].input = 0x852E; RC.fin[1].mapping = 0x8536; RC.fin[1].usage = 0x1907; /* B = SPARE0 */
    RC.fin[6].input = 0x852E; RC.fin[6].mapping = 0x8536; RC.fin[6].usage = 0x1906; /* G = SPARE0.a */
}

static RCportion *rc_portion(unsigned stage, unsigned portion)
{
    int s = (int)(stage - RC_COMBINER0_NV);
    if (s < 0 || s >= 8) return NULL;
    return (portion == RC_ALPHA) ? &RC.stage[s].alpha : &RC.stage[s].rgb;
}


/* ---- display lists ----
 * The emulated NV state calls never reach the driver, so a display list
 * would not capture them. Record them while a list compiles and replay
 * them on glCallList (Championship Tuning Race binds its vertex programs
 * and sets the bone and material constants from lists). */
enum { DL_CPI, DL_CPF, DL_CSP, DL_CIN, DL_COUT, DL_FIN, DL_TRACK, DL_PP, DL_BIND, DL_EN, DL_DIS, DL_CALL };
typedef struct { unsigned char op; unsigned u[10]; float f[4]; } DLop;
typedef struct { unsigned id; DLop *ops; int n, cap; } DLlist;
static DLlist dl_lists[1024];
static int dl_nlists, dl_cur = -1, dl_exec = 1, dl_depth;

static DLlist *dl_find(unsigned id, int create)
{
    for (int i = 0; i < dl_nlists; i++) if (dl_lists[i].id == id) return &dl_lists[i];
    if (!create || dl_nlists >= 1024) return NULL;
    dl_lists[dl_nlists].id = id;
    return &dl_lists[dl_nlists++];
}

/* Returns 1 if the call should take effect now. */
static int dl_rec(int op, const unsigned *u, int nu, const float *f, int nf)
{
    if (dl_cur < 0) return 1;
    DLlist *l = &dl_lists[dl_cur];
    if (l->n == l->cap) {
        int nc = l->cap ? l->cap * 2 : 16;
        DLop *no = realloc(l->ops, (size_t)nc * sizeof *no);
        if (!no) return dl_exec;
        l->ops = no; l->cap = nc;
    }
    DLop *o = &l->ops[l->n++];
    memset(o, 0, sizeof *o);
    o->op = (unsigned char)op;
    for (int i = 0; i < nu && i < 10; i++) o->u[i] = u[i];
    for (int i = 0; i < nf && i < 4; i++) o->f[i] = f[i];
    return dl_exec;
}

void glCombinerParameteriNV(unsigned, int);
void glCombinerParameterfvNV(unsigned, const float *);
void glCombinerStageParameterfvNV(unsigned, unsigned, const float *);
void glCombinerInputNV(unsigned, unsigned, unsigned, unsigned, unsigned, unsigned);
void glCombinerOutputNV(unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned char, unsigned char, unsigned char);
void glFinalCombinerInputNV(unsigned, unsigned, unsigned, unsigned);
void glTrackMatrixNV(unsigned, unsigned, unsigned, unsigned);
void glProgramParameter4fNV(unsigned, unsigned, float, float, float, float);
void glBindProgramNV(unsigned, unsigned);
void glEnable(unsigned);
void glDisable(unsigned);
void glCallList(unsigned);

static void dl_replay(unsigned id)
{
    DLlist *l = dl_find(id, 0);
    if (!l || dl_depth > 16) return;
    dl_depth++;
    for (int i = 0; i < l->n; i++) {
        const DLop *o = &l->ops[i];
        switch (o->op) {
        case DL_CPI: glCombinerParameteriNV(o->u[0], (int)o->u[1]); break;
        case DL_CPF: glCombinerParameterfvNV(o->u[0], o->f); break;
        case DL_CSP: glCombinerStageParameterfvNV(o->u[0], o->u[1], o->f); break;
        case DL_CIN: glCombinerInputNV(o->u[0], o->u[1], o->u[2], o->u[3], o->u[4], o->u[5]); break;
        case DL_COUT: glCombinerOutputNV(o->u[0], o->u[1], o->u[2], o->u[3], o->u[4], o->u[5], o->u[6],
                                         (unsigned char)o->u[7], (unsigned char)o->u[8], (unsigned char)o->u[9]); break;
        case DL_FIN: glFinalCombinerInputNV(o->u[0], o->u[1], o->u[2], o->u[3]); break;
        case DL_TRACK: glTrackMatrixNV(o->u[0], o->u[1], o->u[2], o->u[3]); break;
        case DL_PP: glProgramParameter4fNV(o->u[0], o->u[1], o->f[0], o->f[1], o->f[2], o->f[3]); break;
        case DL_BIND: glBindProgramNV(o->u[0], o->u[1]); break;
        case DL_EN: glEnable(o->u[0]); break;
        case DL_DIS: glDisable(o->u[0]); break;
        case DL_CALL: dl_replay(o->u[0]); break;
        }
    }
    dl_depth--;
}

void glNewList(unsigned list, unsigned mode)
{
    DLlist *l = nv_native ? NULL : dl_find(list, 1);
    if (l) { l->n = 0; dl_cur = (int)(l - dl_lists); dl_exec = (mode == 0x1301 /* COMPILE_AND_EXECUTE */); }
    static void (*real)(unsigned, unsigned);
    if (!real) real = dlsym(RTLD_NEXT, "glNewList");
    if (real) real(list, mode);
}
void glEndList(void)
{
    dl_cur = -1; dl_exec = 1;
    static void (*real)(void);
    if (!real) real = dlsym(RTLD_NEXT, "glEndList");
    if (real) real();
}
void glCallList(unsigned list)
{
    unsigned u = list;
    if (dl_rec(DL_CALL, &u, 1, NULL, 0)) {
        /* Replay outside any list being compiled, then let the driver run its part. */
        int cur = dl_cur; dl_cur = -1; dl_replay(list); dl_cur = cur;
    }
    static void (*real)(unsigned);
    if (!real) real = dlsym(RTLD_NEXT, "glCallList");
    if (real) real(list);
}

void glCombinerParameteriNV(unsigned pname, int param)
{
    if (nv_native) { static void (*r)(unsigned,int); if (!r) r = dlsym(RTLD_NEXT, "glCombinerParameteriNV"); if (r) r(pname, param); return; }
    { unsigned u[2] = {pname, (unsigned)param}; if (!dl_rec(DL_CPI, u, 2, NULL, 0)) return; }
    rc_init_defaults();
    if (pname == RC_NUM_GENERAL_COMBINERS_NV) { RC.num = param; RC.dirty = 1; }
}
void glCombinerParameterfvNV(unsigned pname, const float *params)
{
    if (nv_native) { static void (*r)(unsigned,const float*); if (!r) r = dlsym(RTLD_NEXT, "glCombinerParameterfvNV"); if (r) r(pname, params); return; }
    if (params) { unsigned u = pname; int n = (pname == RC_CONSTANT_COLOR0_NV || pname == RC_CONSTANT_COLOR1_NV) ? 4 : 1; if (!dl_rec(DL_CPF, &u, 1, params, n)) return; }
    rc_init_defaults();
    if (!params) return;
    if (pname == RC_CONSTANT_COLOR0_NV) { for (int i=0;i<4;i++) RC.c0[i]=params[i]; }
    else if (pname == RC_CONSTANT_COLOR1_NV) { for (int i=0;i<4;i++) RC.c1[i]=params[i]; }
    RC.dirty = 1;
}
void glCombinerStageParameterfvNV(unsigned stage, unsigned pname, const float *params)
{
    if (nv_native) { static void (*r)(unsigned,unsigned,const float*); if (!r) r = dlsym(RTLD_NEXT, "glCombinerStageParameterfvNV"); if (r) r(stage, pname, params); return; }
    if (params) { unsigned u[2] = {stage, pname}; if (!dl_rec(DL_CSP, u, 2, params, 4)) return; }
    int s = (int)(stage - RC_COMBINER0_NV);
    if (s < 0 || s >= 8 || !params) return;
    float *d = (pname == RC_CONSTANT_COLOR0_NV) ? RC.sc0[s] : (pname == RC_CONSTANT_COLOR1_NV) ? RC.sc1[s] : NULL;
    if (d) for (int i = 0; i < 4; i++) d[i] = params[i];
}
void glCombinerInputNV(unsigned stage, unsigned portion, unsigned variable, unsigned input, unsigned mapping, unsigned usage)
{
    if (nv_native) { static void (*r)(unsigned,unsigned,unsigned,unsigned,unsigned,unsigned); if (!r) r = dlsym(RTLD_NEXT, "glCombinerInputNV"); if (r) r(stage, portion, variable, input, mapping, usage); return; }
    { unsigned u[6] = {stage, portion, variable, input, mapping, usage}; if (!dl_rec(DL_CIN, u, 6, NULL, 0)) return; }
    rc_init_defaults();
    RCportion *p = rc_portion(stage, portion);
    if (!p) return;
    RCin *in = (variable == RC_VARIABLE_A_NV) ? &p->a :
               (variable == RC_VARIABLE_A_NV+1) ? &p->b :
               (variable == RC_VARIABLE_A_NV+2) ? &p->c :
               (variable == RC_VARIABLE_A_NV+3) ? &p->d : NULL;
    if (!in) return;
    in->input = input; in->mapping = mapping; in->usage = usage;
    RC.dirty = 1;
}
void glCombinerOutputNV(unsigned stage, unsigned portion, unsigned ab, unsigned cd, unsigned sum, unsigned scale, unsigned bias, unsigned char abDot, unsigned char cdDot, unsigned char mux)
{
    if (nv_native) { static void (*r)(unsigned,unsigned,unsigned,unsigned,unsigned,unsigned,unsigned,unsigned char,unsigned char,unsigned char); if (!r) r = dlsym(RTLD_NEXT, "glCombinerOutputNV"); if (r) r(stage, portion, ab, cd, sum, scale, bias, abDot, cdDot, mux); return; }
    { unsigned u[10] = {stage, portion, ab, cd, sum, scale, bias, abDot, cdDot, mux}; if (!dl_rec(DL_COUT, u, 10, NULL, 0)) return; }
    rc_init_defaults();
    RCportion *p = rc_portion(stage, portion);
    if (!p) return;
    p->abOut = ab; p->cdOut = cd; p->sumOut = sum; p->scale = scale; p->bias = bias;
    p->abDot = abDot; p->cdDot = cdDot; p->mux = mux;
    RC.dirty = 1;
}
void glFinalCombinerInputNV(unsigned variable, unsigned input, unsigned mapping, unsigned usage)
{
    if (nv_native) { static void (*r)(unsigned,unsigned,unsigned,unsigned); if (!r) r = dlsym(RTLD_NEXT, "glFinalCombinerInputNV"); if (r) r(variable, input, mapping, usage); return; }
    { unsigned u[4] = {variable, input, mapping, usage}; if (!dl_rec(DL_FIN, u, 4, NULL, 0)) return; }
    rc_init_defaults();
    int i = (int)(variable - RC_VARIABLE_A_NV);
    if (i < 0 || i > 6) return;
    RC.fin[i].input = input; RC.fin[i].mapping = mapping; RC.fin[i].usage = usage;
    RC.dirty = 1;
}

/* glEnable/glDisable interposers: catch register-combiner enable, pass the
 * rest through. (The loader resolves the real glEnable separately via dlsym
 * for its own scissor use, so that path is unaffected.) */
void glTrackMatrixNV(unsigned target, unsigned address, unsigned matrix, unsigned transform)
{
    if (nv_native) { static void (*r)(unsigned,unsigned,unsigned,unsigned); if (!r) r = dlsym(RTLD_NEXT, "glTrackMatrixNV"); if (r) r(target, address, matrix, transform); return; }
    { unsigned u[4] = {target, address, matrix, transform}; if (!dl_rec(DL_TRACK, u, 4, NULL, 0)) return; }
    /* Keep one track per address. GL_NONE stops tracking it, so a program can
     * set that constant directly (CTR untracks the MVP for its render-to-
     * texture camera and writes it by hand); treating GL_NONE as "track MVP"
     * overwrote those constants with a degenerate matrix and blacked the pass. */
    int slot = -1;
    rc_resolve();
    /* Tracked constants hold the matrix as of now; untracking freezes them. */
    vp_update_tracked();
    for (int i = 0; i < vp_ntrack; i++) if (vp_track[i].addr == (int)address) { slot = i; break; }
    if (matrix == 0 /* GL_NONE */) {
        if (slot >= 0) vp_track[slot] = vp_track[--vp_ntrack];
    } else {
        if (slot < 0 && vp_ntrack < 16) slot = vp_ntrack++;
        if (slot >= 0) { vp_track[slot].addr = (int)address; vp_track[slot].matrix = matrix; vp_track[slot].xform = transform; }
        vp_update_tracked();
    }
    static void (*real)(unsigned,unsigned,unsigned,unsigned) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "glTrackMatrixNV");
    if (real) real(target, address, matrix, transform);
}
static void vp_set_const(unsigned index, float x, float y, float z, float w)
{
    if (index < VP_NCONST) { vp_c[index][0]=x; vp_c[index][1]=y; vp_c[index][2]=z; vp_c[index][3]=w; }
}
void glProgramParameter4fNV(unsigned target, unsigned index, float x, float y, float z, float w)
{
    if (nv_native) { static void (*r)(unsigned,unsigned,float,float,float,float); if (!r) r = dlsym(RTLD_NEXT, "glProgramParameter4fNV"); if (r) r(target, index, x, y, z, w); return; }
    { unsigned u[2] = {target, index}; float f[4] = {x, y, z, w}; if (!dl_rec(DL_PP, u, 2, f, 4)) return; }
    vp_set_const(index, x, y, z, w);
    static void (*real)(unsigned,unsigned,float,float,float,float) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "glProgramParameter4fNV");
    if (real) real(target, index, x, y, z, w);
}
void glProgramParameter4fvNV(unsigned target, unsigned index, const float *v)
{
    if (nv_native) { static void (*r)(unsigned,unsigned,const float*); if (!r) r = dlsym(RTLD_NEXT, "glProgramParameter4fvNV"); if (r) r(target, index, v); return; }
    glProgramParameter4fNV(target, index, v[0], v[1], v[2], v[3]);
    static void (*real)(unsigned,unsigned,const float*) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "glProgramParameter4fvNV");
    if (real) real(target, index, v);
}
void glProgramParameter4dNV(unsigned target, unsigned index, double x, double y, double z, double w)
{
    if (nv_native) { static void (*r)(unsigned,unsigned,double,double,double,double); if (!r) r = dlsym(RTLD_NEXT, "glProgramParameter4dNV"); if (r) r(target, index, x, y, z, w); return; }
    glProgramParameter4fNV(target, index, (float)x, (float)y, (float)z, (float)w);
    static void (*real)(unsigned,unsigned,double,double,double,double)=NULL;
    if(!real) real=dlsym(RTLD_NEXT,"glProgramParameter4dNV");
    if(real) real(target,index,x,y,z,w);
}
void glProgramParameter4dvNV(unsigned target, unsigned index, const double *v)
{
    if (nv_native) { static void (*r)(unsigned,unsigned,const double*); if (!r) r = dlsym(RTLD_NEXT, "glProgramParameter4dvNV"); if (r) r(target, index, v); return; }
    glProgramParameter4fNV(target, index,(float)v[0],(float)v[1],(float)v[2],(float)v[3]);
    static void (*real)(unsigned,unsigned,const double*)=NULL;
    if(!real) real=dlsym(RTLD_NEXT,"glProgramParameter4dvNV");
    if(real) real(target,index,v);
}
void glProgramParameters4dvNV(unsigned target, unsigned index, unsigned count, const double *v)
{
    if (nv_native) { static void (*r)(unsigned,unsigned,unsigned,const double*); if (!r) r = dlsym(RTLD_NEXT, "glProgramParameters4dvNV"); if (r) r(target, index, count, v); return; }
    for(unsigned i=0;i<count;i++) glProgramParameter4fNV(target, index+i,(float)v[i*4],(float)v[i*4+1],(float)v[i*4+2],(float)v[i*4+3]);
    static void (*real)(unsigned,unsigned,unsigned,const double*)=NULL;
    if(!real) real=dlsym(RTLD_NEXT,"glProgramParameters4dvNV");
    if(real) real(target,index,count,v);
}
void glProgramParameters4fvNV(unsigned target, unsigned index, unsigned count, const float *v)
{
    if (nv_native) { static void (*r)(unsigned,unsigned,unsigned,const float*); if (!r) r = dlsym(RTLD_NEXT, "glProgramParameters4fvNV"); if (r) r(target, index, count, v); return; }
    for (unsigned i = 0; i < count; i++) glProgramParameter4fNV(target, index+i, v[i*4], v[i*4+1], v[i*4+2], v[i*4+3]);
    static void (*real)(unsigned,unsigned,unsigned,const float*) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "glProgramParameters4fvNV");
    if (real) real(target, index, count, v);
}
void glLoadProgramNV(unsigned target, unsigned id, int len, const unsigned char *prog)
{
    if (nv_native) { static void (*r)(unsigned,unsigned,int,const unsigned char*); if (!r) r = dlsym(RTLD_NEXT, "glLoadProgramNV"); if (r) r(target, id, len, prog); return; }
    VPprog *vpp = vp_by_id(id);
    if (!vpp && vp_nprog < VP_MAXPROG) { vpp = &vp_prog[vp_nprog++]; vpp->id = id; }
    if (vpp) {
        free(vpp->src);
        vpp->target = target;
        vpp->src = (char *)malloc(len + 1);
        if (vpp->src) { memcpy(vpp->src, prog, len); vpp->src[len] = 0; }
        vpp->glsl_ok = 0;
        if (target == 0x8620 /* VERTEX_PROGRAM_NV */) vp_translate(vpp);
    }
    static void (*real)(unsigned,unsigned,int,const unsigned char*) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "glLoadProgramNV");
    if (real) real(target, id, len, prog);
}
void glBindProgramNV(unsigned target, unsigned id)
{
    if (nv_native) { static void (*r)(unsigned,unsigned); if (!r) r = dlsym(RTLD_NEXT, "glBindProgramNV"); if (r) r(target, id); return; }
    { unsigned u[2] = {target, id}; if (!dl_rec(DL_BIND, u, 2, NULL, 0)) return; }
    if (target == 0x8620 /* VERTEX_PROGRAM_NV */) {
        vp_cur = -1;
        for (int i = 0; i < vp_nprog; i++) if (vp_prog[i].id == id && vp_prog[i].target == target) { vp_cur = i; break; }
        RC.dirty = 1;
    }
    static void (*real)(unsigned,unsigned) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "glBindProgramNV");
    if (real) real(target, id);
}
static void vw_set(int on);
void glEnable(unsigned cap)
{
    if (nv_native && (cap != 0x8509 /* GL_VERTEX_WEIGHTING_EXT */ || vw_native)) { static void (*r)(unsigned); if (!r) r = dlsym(RTLD_NEXT, "glEnable"); if (r) r(cap); return; }
    if (cap == RC_REGISTER_COMBINERS_NV || cap == 0x8535 || cap == 0x8620) { unsigned u = cap; if (!dl_rec(DL_EN, &u, 1, NULL, 0)) return; }
    if (cap == RC_REGISTER_COMBINERS_NV)
    {
        static int inited; if (!inited) { inited = 1; rc_init_defaults(); }
        RC.enabled = 1; return;
    }
    if (cap == 0x8535 /* GL_PER_STAGE_CONSTANTS_NV */) { RC.per_stage = 1; RC.dirty = 1; return; }
    if (cap == 0x8509 /* GL_VERTEX_WEIGHTING_EXT */) { vw_set(1); return; }
    if (cap == 0x8620 /* GL_VERTEX_PROGRAM_NV */) { vp_on = 1; RC.dirty = 1; }
    static void (*real)(unsigned) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "glEnable");
    if (real) real(cap);
}
void glDisable(unsigned cap)
{
    if (nv_native && (cap != 0x8509 /* GL_VERTEX_WEIGHTING_EXT */ || vw_native)) { static void (*r)(unsigned); if (!r) r = dlsym(RTLD_NEXT, "glDisable"); if (r) r(cap); return; }
    if (cap == RC_REGISTER_COMBINERS_NV || cap == 0x8535 || cap == 0x8620) { unsigned u = cap; if (!dl_rec(DL_DIS, &u, 1, NULL, 0)) return; }
    if (cap == RC_REGISTER_COMBINERS_NV)
    {
        RC.enabled = 0;
        rc_resolve();
        if (p_glUseProgram) p_glUseProgram(0);
        return;
    }
    if (cap == 0x8535 /* GL_PER_STAGE_CONSTANTS_NV */) { RC.per_stage = 0; RC.dirty = 1; return; }
    if (cap == 0x8509 /* GL_VERTEX_WEIGHTING_EXT */) { vw_set(0); return; }
    if (cap == 0x8620 /* GL_VERTEX_PROGRAM_NV */) { vp_on = 0; RC.dirty = 1; }
    static void (*real)(unsigned) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "glDisable");
    if (real) real(cap);
}

/* Many of the entry points we interpose are GL extension functions the game
 * resolves through glXGetProcAddress rather than the dynamic linker, which
 * would bypass our LD_PRELOAD symbols.  Return our versions by name. */
void glViewport(int, int, int, int);
void glCombinerParameteriNV(unsigned, int);
void glCombinerParameterfvNV(unsigned, const float *);
void glCombinerStageParameterfvNV(unsigned, unsigned, const float *);
void glCombinerInputNV(unsigned, unsigned, unsigned, unsigned, unsigned, unsigned);
void glCombinerOutputNV(unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned char, unsigned char, unsigned char);
void glFinalCombinerInputNV(unsigned, unsigned, unsigned, unsigned);
void glLoadProgramNV(unsigned, unsigned, int, const unsigned char *);
void glBindProgramNV(unsigned, unsigned);
void glProgramParameter4fNV(unsigned, unsigned, float, float, float, float);
void glProgramParameter4fvNV(unsigned, unsigned, const float *);
void glProgramParameters4fvNV(unsigned, unsigned, unsigned, const float *);
void glTrackMatrixNV(unsigned, unsigned, unsigned, unsigned);
void glEnable(unsigned);
void glDisable(unsigned);
void glDrawArrays(unsigned, int, int);
void glDrawElements(unsigned, int, unsigned, const void *);


typedef void (*gl_generic_fn)(void);
static gl_generic_fn gaelco_resolve(const char *name)
{
    if (!name) return NULL;
#define GPA(n, fn) if (!strcmp(name, n)) return (gl_generic_fn)(void *)fn
    GPA("glViewport", glViewport);
    GPA("glEnable", glEnable);
    GPA("glDisable", glDisable);
    GPA("glDrawArrays", glDrawArrays);
    GPA("glDrawElements", glDrawElements);
    GPA("glCombinerParameteriNV", glCombinerParameteriNV);
    GPA("glCombinerParameterfvNV", glCombinerParameterfvNV);
    GPA("glCombinerStageParameterfvNV", glCombinerStageParameterfvNV);
    GPA("glCombinerInputNV", glCombinerInputNV);
    GPA("glCombinerOutputNV", glCombinerOutputNV);
    GPA("glFinalCombinerInputNV", glFinalCombinerInputNV);
    GPA("glLoadProgramNV", glLoadProgramNV);
    GPA("glBindProgramNV", glBindProgramNV);
    GPA("glProgramParameter4fNV", glProgramParameter4fNV);
    GPA("glProgramParameter4fvNV", glProgramParameter4fvNV);
    GPA("glProgramParameters4fvNV", glProgramParameters4fvNV);
    GPA("glTrackMatrixNV", glTrackMatrixNV);
#undef GPA
    return NULL;
}
/* Log the full set of GL entry points each game resolves, and whether we or the
 * real driver can satisfy them, so missing compatibility coverage is visible. */
static gl_generic_fn gaelco_gpa(const char *name, const char *via)
{
    gl_generic_fn mine = gaelco_resolve(name);
    static gl_generic_fn (*real)(const unsigned char *) = NULL;
    if (!real) real = (gl_generic_fn (*)(const unsigned char *))dlsym(RTLD_NEXT, "glXGetProcAddressARB");
    gl_generic_fn r = (!mine && real) ? real((const unsigned char *)name) : NULL;
    return mine ? mine : r;
}
gl_generic_fn glXGetProcAddress(const unsigned char *name)
{
    return gaelco_gpa((const char *)name, "glx");
}
gl_generic_fn glXGetProcAddressARB(const unsigned char *name)
{
    return gaelco_gpa((const char *)name, "arb");
}

/* ===================================================================== *
 *  Legacy NVIDIA / EXT entry-point compatibility                        *
 *                                                                       *
 *  The games link these symbols directly; Mesa exports them but as      *
 *  no-ops or failures, which silently breaks geometry submission and    *
 *  visibility. Interpose working substitutes.                           *
 * ===================================================================== */

/* (GL_NV_vertex_array_range memory is handled by the shim's own
 * glXAllocateMemoryNV / glVertexArrayRangeNV above.) */

/* GL_NV_occlusion_query: report everything as visible so the games never cull
 * the scene when the absent hardware query would have returned a sample count. */
/* In native mode these reach the driver's own NV implementation. */
#define NV_FWD(name, proto, ...) do { if (nv_native) { static void (*r) proto; if (!r) r = (void (*) proto)dlsym(RTLD_NEXT, name); if (r) r(__VA_ARGS__); return; } } while (0)
#define NV_FWDR(type, name, proto, ...) do { if (nv_native) { static type (*r) proto; if (!r) r = (type (*) proto)dlsym(RTLD_NEXT, name); if (r) return r(__VA_ARGS__); } } while (0)

static unsigned nv_occ_next = 1;
void glGenOcclusionQueriesNV(int n, unsigned *ids)
{ NV_FWD("glGenOcclusionQueriesNV", (int, unsigned *), n, ids); for (int i = 0; i < n; i++) ids[i] = nv_occ_next++; }
void glDeleteOcclusionQueriesNV(int n, const unsigned *ids)
{ NV_FWD("glDeleteOcclusionQueriesNV", (int, const unsigned *), n, ids); }
void glBeginOcclusionQueryNV(unsigned id) { NV_FWD("glBeginOcclusionQueryNV", (unsigned), id); }
void glEndOcclusionQueryNV(void) { NV_FWD("glEndOcclusionQueryNV", (void)); }
void glGetOcclusionQueryivNV(unsigned id, unsigned pname, int *params)
{
    NV_FWD("glGetOcclusionQueryivNV", (unsigned, unsigned, int *), id, pname, params);
    if (params) *params = (pname == 0x8867 /* PIXEL_COUNT_AVAILABLE_NV */) ? 1 : 0x7FFFFFFF;
}
void glGetOcclusionQueryuivNV(unsigned id, unsigned pname, unsigned *params)
{
    NV_FWD("glGetOcclusionQueryuivNV", (unsigned, unsigned, unsigned *), id, pname, params);
    if (params) *params = (pname == 0x8867) ? 1u : 0x7FFFFFFFu;
}
unsigned char glIsOcclusionQueryNV(unsigned id) { NV_FWDR(unsigned char, "glIsOcclusionQueryNV", (unsigned), id); return id != 0; }

/* GL_NV_fence: sync objects, so the game only rewrites arena data the GPU
 * has finished with. */
static unsigned nv_fence_next = 1;
static void **nv_syncs;
static unsigned nv_nsyncs;
static void *(*nv_FenceSync)(unsigned, unsigned);
static unsigned (*nv_ClientWaitSync)(void *, unsigned, unsigned long long);
static void (*nv_DeleteSync)(void *);

static void **nv_sync(unsigned fence)
{
    if (!nv_FenceSync)
    {
        nv_FenceSync = SDL_GL_GetProcAddress("glFenceSync");
        nv_ClientWaitSync = SDL_GL_GetProcAddress("glClientWaitSync");
        nv_DeleteSync = SDL_GL_GetProcAddress("glDeleteSync");
    }
    if (!nv_FenceSync || !nv_ClientWaitSync || !nv_DeleteSync || !fence || fence > 65536) return NULL;
    if (fence >= nv_nsyncs)
    {
        unsigned n = fence + 64;
        void **p = realloc(nv_syncs, n * sizeof *p);
        if (!p) return NULL;
        memset(p + nv_nsyncs, 0, (n - nv_nsyncs) * sizeof *p);
        nv_syncs = p;
        nv_nsyncs = n;
    }
    return &nv_syncs[fence];
}

/* Wait for a fence, with a time limit of 0 to only test it. */
static int nv_wait(unsigned fence, unsigned long long timeout)
{
    void **s = nv_sync(fence);
    if (!s || !*s) return 1;
    /* SYNC_FLUSH_COMMANDS_BIT; TIMEOUT_EXPIRED, WAIT_FAILED */
    unsigned r = nv_ClientWaitSync(*s, 0x1, timeout);
    return r != 0x911B && r != 0x911D;
}

void glGenFencesNV(int n, unsigned *fences)
{ NV_FWD("glGenFencesNV", (int, unsigned *), n, fences); for (int i = 0; i < n; i++) fences[i] = nv_fence_next++; }
void glDeleteFencesNV(int n, const unsigned *fences)
{
    NV_FWD("glDeleteFencesNV", (int, const unsigned *), n, fences);
    for (int i = 0; i < n; i++)
    {
        void **s = nv_sync(fences[i]);
        if (s && *s) { nv_DeleteSync(*s); *s = NULL; }
    }
}
void glSetFenceNV(unsigned fence, unsigned condition)
{
    NV_FWD("glSetFenceNV", (unsigned, unsigned), fence, condition);
    void **s = nv_sync(fence);
    if (!s) return;
    if (*s) nv_DeleteSync(*s);
    *s = nv_FenceSync(0x9117 /* SYNC_GPU_COMMANDS_COMPLETE */, 0);
}
unsigned char glTestFenceNV(unsigned fence) { NV_FWDR(unsigned char, "glTestFenceNV", (unsigned), fence); return (unsigned char)nv_wait(fence, 0); }
void glFinishFenceNV(unsigned fence) { NV_FWD("glFinishFenceNV", (unsigned), fence); nv_wait(fence, ~0ull); }
unsigned char glIsFenceNV(unsigned fence) { NV_FWDR(unsigned char, "glIsFenceNV", (unsigned), fence); return fence != 0; }
void glGetFenceivNV(unsigned fence, unsigned pname, int *params)
{
    NV_FWD("glGetFenceivNV", (unsigned, unsigned, int *), fence, pname, params);
    /* FENCE_STATUS_NV is whether it has passed; FENCE_CONDITION_NV the one */
    if (params) *params = pname == 0x84F3 ? nv_wait(fence, 0) : 0x84F2 /* ALL_COMPLETED_NV */;
}

/* GL_NV_vertex_program: object-name generation (the program text itself is
 * translated to GLSL elsewhere). */
static unsigned nv_prog_next = 1;
void glGenProgramsNV(int n, unsigned *programs)
{ NV_FWD("glGenProgramsNV", (int, unsigned *), n, programs); for (int i = 0; i < n; i++) programs[i] = nv_prog_next++; }
void glDeleteProgramsNV(int n, const unsigned *programs) { NV_FWD("glDeleteProgramsNV", (int, const unsigned *), n, programs); }
unsigned char glIsProgramNV(unsigned id) { NV_FWDR(unsigned char, "glIsProgramNV", (unsigned), id); return id != 0; }

/* GL_EXT_vertex_weighting: Tokyo Cop skins its characters by blending two
 * modelview matrices per vertex, eye = w * (MV0 v) + (1 - w) * (MV1 v), with
 * MV1 loaded through glMatrixMode(GL_MODELVIEW1_EXT). Mesa has neither, so
 * keep MV1 in software and blend the vertices into eye space on the CPU,
 * drawing them with an identity modelview so the rest of the fixed-function
 * pipeline (lighting, fog, combiners) works on the result unchanged. */
#define VW_MODELVIEW1     0x850A
#define VW_WEIGHTING      0x8509
#define VW_WEIGHT_ARRAY   0x850C
static float vw_mv1[32][16];
static int vw_sp, vw_mode1, vw_on, vw_arr_on, vw_vtx_on, vw_nrm_on;
static float vw_cur = 1.0f;
static struct { int size; unsigned type; int stride; const void *ptr; } vw_w, vw_v, vw_n;
static int vw_inited;

static void vw_init(void)
{
    if (vw_inited) return;
    vw_inited = 1;
    for (int i = 0; i < 16; i++) vw_mv1[0][i] = (i % 5 == 0) ? 1.0f : 0.0f;
}
static void vw_mult(const float *b)
{
    float *m = vw_mv1[vw_sp], r[16];
    for (int c = 0; c < 4; c++)
        for (int row = 0; row < 4; row++)
            r[c*4+row] = m[row]*b[c*4] + m[4+row]*b[c*4+1] + m[8+row]*b[c*4+2] + m[12+row]*b[c*4+3];
    memcpy(m, r, sizeof r);
}

void glVertexWeightPointerEXT(int size, unsigned type, int stride, const void *pointer)
{
    if (vw_native) { static void (*r)(int,unsigned,int,const void*); if (!r) r = dlsym(RTLD_NEXT, "glVertexWeightPointerEXT"); if (r) r(size, type, stride, pointer); return; }
    vw_w.size = size; vw_w.type = type; vw_w.stride = stride; vw_w.ptr = pointer; }
void glVertexWeightfEXT(float weight)
{
    if (vw_native) { static void (*r)(float); if (!r) r = dlsym(RTLD_NEXT, "glVertexWeightfEXT"); if (r) r(weight); return; }
    vw_cur = weight;
}
void glVertexWeightfvEXT(const float *weight)
{
    if (vw_native) { static void (*r)(const float*); if (!r) r = dlsym(RTLD_NEXT, "glVertexWeightfvEXT"); if (r) r(weight); return; }
    if (weight) vw_cur = weight[0];
}

#define VW_REAL(name, ret, args) static ret (*real) args; if (!real) real = (ret (*) args)dlsym(RTLD_NEXT, name)
void glMatrixMode(unsigned mode)
{
    vw_init();
    vw_mode1 = !vw_native && mode == VW_MODELVIEW1;
    if (vw_mode1) return;
    VW_REAL("glMatrixMode", void, (unsigned)); real(mode);
}
void glLoadIdentity(void)
{
    if (vw_mode1) { for (int i = 0; i < 16; i++) vw_mv1[vw_sp][i] = (i % 5 == 0) ? 1.0f : 0.0f; return; }
    VW_REAL("glLoadIdentity", void, (void)); real();
}
void glLoadMatrixf(const float *m)
{
    if (vw_mode1) { memcpy(vw_mv1[vw_sp], m, 16 * sizeof(float)); return; }
    VW_REAL("glLoadMatrixf", void, (const float *)); real(m);
}
void glLoadMatrixd(const double *m)
{
    if (vw_mode1) { for (int i = 0; i < 16; i++) vw_mv1[vw_sp][i] = (float)m[i]; return; }
    VW_REAL("glLoadMatrixd", void, (const double *)); real(m);
}
void glMultMatrixf(const float *m)
{
    if (vw_mode1) { vw_mult(m); return; }
    VW_REAL("glMultMatrixf", void, (const float *)); real(m);
}
void glMultMatrixd(const double *m)
{
    if (vw_mode1) { float f[16]; for (int i = 0; i < 16; i++) f[i] = (float)m[i]; vw_mult(f); return; }
    VW_REAL("glMultMatrixd", void, (const double *)); real(m);
}
void glTranslatef(float x, float y, float z)
{
    if (vw_mode1) { float t[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, x,y,z,1}; vw_mult(t); return; }
    VW_REAL("glTranslatef", void, (float, float, float)); real(x, y, z);
}
void glScalef(float x, float y, float z)
{
    if (vw_mode1) { float t[16] = {x,0,0,0, 0,y,0,0, 0,0,z,0, 0,0,0,1}; vw_mult(t); return; }
    VW_REAL("glScalef", void, (float, float, float)); real(x, y, z);
}
void glRotatef(float a, float x, float y, float z)
{
    if (vw_mode1) {
        float l = sqrtf(x*x + y*y + z*z); if (l == 0.0f) return;
        x /= l; y /= l; z /= l;
        float c = cosf(a * 3.14159265f / 180.0f), sn = sinf(a * 3.14159265f / 180.0f), k = 1.0f - c;
        float t[16] = { x*x*k + c,   y*x*k + z*sn, x*z*k - y*sn, 0,
                        x*y*k - z*sn, y*y*k + c,   y*z*k + x*sn, 0,
                        x*z*k + y*sn, y*z*k - x*sn, z*z*k + c,   0,
                        0, 0, 0, 1 };
        vw_mult(t); return;
    }
    VW_REAL("glRotatef", void, (float, float, float, float)); real(a, x, y, z);
}
void glPushMatrix(void)
{
    if (vw_mode1) { if (vw_sp < 31) { memcpy(vw_mv1[vw_sp + 1], vw_mv1[vw_sp], sizeof vw_mv1[0]); vw_sp++; } return; }
    VW_REAL("glPushMatrix", void, (void)); real();
}
void glPopMatrix(void)
{
    if (vw_mode1) { if (vw_sp > 0) vw_sp--; return; }
    VW_REAL("glPopMatrix", void, (void)); real();
}
void glVertexPointer(int size, unsigned type, int stride, const void *ptr)
{
    vw_v.size = size; vw_v.type = type; vw_v.stride = stride; vw_v.ptr = ptr;
    VW_REAL("glVertexPointer", void, (int, unsigned, int, const void *));
    unsigned va = va_begin(0x8892, &ptr); real(size, type, stride, ptr); va_unbind(va);
}
void glNormalPointer(unsigned type, int stride, const void *ptr)
{
    vw_n.size = 3; vw_n.type = type; vw_n.stride = stride; vw_n.ptr = ptr;
    VW_REAL("glNormalPointer", void, (unsigned, int, const void *));
    unsigned va = va_begin(0x8892, &ptr); real(type, stride, ptr); va_unbind(va);
}
void glColorPointer(int size, unsigned type, int stride, const void *ptr)
{
    VW_REAL("glColorPointer", void, (int, unsigned, int, const void *));
    unsigned va = va_begin(0x8892, &ptr); real(size, type, stride, ptr); va_unbind(va);
}
void glTexCoordPointer(int size, unsigned type, int stride, const void *ptr)
{
    VW_REAL("glTexCoordPointer", void, (int, unsigned, int, const void *));
    unsigned va = va_begin(0x8892, &ptr); real(size, type, stride, ptr); va_unbind(va);
}
static void vw_client(unsigned cap, int on)
{
    if (cap == 0x8074 /* VERTEX_ARRAY */) vw_vtx_on = on;
    else if (cap == 0x8075 /* NORMAL_ARRAY */) vw_nrm_on = on;
    else if (cap == VW_WEIGHT_ARRAY) vw_arr_on = on;
}
void glEnableClientState(unsigned cap)
{
    vw_client(cap, 1);
    if (cap == VW_WEIGHT_ARRAY && !vw_native) return;
    VW_REAL("glEnableClientState", void, (unsigned)); real(cap);
}
void glDisableClientState(unsigned cap)
{
    vw_client(cap, 0);
    if (cap == VW_WEIGHT_ARRAY && !vw_native) return;
    VW_REAL("glDisableClientState", void, (unsigned)); real(cap);
}

static void vw_set(int on) { vw_on = on && !vw_native; }
static float *vw_pos, *vw_nrm;
static unsigned vw_cap;
static int vw_active;

/* Blend vertices lo..hi into eye space and point the arrays at the result. */
/* The blended vertices go to the GPU through a mapped buffer in two halves:
 * as client arrays, a driver copies them at every draw, and Tokyo Cop's
 * characters are about a thousand draws a frame (gigabytes of copies queued
 * on Adreno). A half is reused once the GPU has finished with it. */
#define VW_HALF (16u << 20)
static unsigned vr_buf, vr_half;
static size_t vr_cur;
static char *vr_base;
static void *vr_fence[2];
static void (*vr_BindBuffer)(unsigned, unsigned);
static void *(*vr_FenceSync)(unsigned, unsigned);
static unsigned (*vr_ClientWaitSync)(void *, unsigned, unsigned long long);
static void (*vr_DeleteSync)(void *);

static int vr_init(void)
{
    static int tried;
    if (vr_buf || tried) return vr_buf != 0;
    tried = 1;
    void (*gen)(int, unsigned *) = SDL_GL_GetProcAddress("glGenBuffers");
    void (*storage)(unsigned, long, const void *, unsigned) = SDL_GL_GetProcAddress("glBufferStorage");
    void *(*map)(unsigned, long, long, unsigned) = SDL_GL_GetProcAddress("glMapBufferRange");
    void (*geti)(unsigned, int *) = dlsym(RTLD_NEXT, "glGetIntegerv");
    vr_BindBuffer = SDL_GL_GetProcAddress("glBindBuffer");
    vr_FenceSync = SDL_GL_GetProcAddress("glFenceSync");
    vr_ClientWaitSync = SDL_GL_GetProcAddress("glClientWaitSync");
    vr_DeleteSync = SDL_GL_GetProcAddress("glDeleteSync");
    if (!gen || !storage || !map || !geti || !vr_BindBuffer || !vr_FenceSync || !vr_ClientWaitSync || !vr_DeleteSync)
        return 0;
    /* MAP_WRITE | MAP_PERSISTENT | MAP_COHERENT */
    const unsigned flags = 0x0002 | 0x0040 | 0x0080;
    int bound = 0;
    geti(0x8894 /* ARRAY_BUFFER_BINDING */, &bound);
    gen(1, &vr_buf);
    vr_BindBuffer(0x8892, vr_buf);
    storage(0x8892, 2L * VW_HALF, NULL, flags);
    vr_base = map(0x8892, 0, 2L * VW_HALF, flags);
    vr_BindBuffer(0x8892, (unsigned)bound);
    if (!vr_base)
    {
        void (*del)(int, const unsigned *) = SDL_GL_GetProcAddress("glDeleteBuffers");
        if (del) del(1, &vr_buf);
        vr_buf = 0;
    }
    return vr_buf != 0;
}

/* Room for len bytes, at an offset of at least min_off so that the pointer
 * handed to GL (the offset less the first vertex's) is not negative. */
static int vr_alloc(size_t len, size_t min_off, size_t *off)
{
    for (int tries = 0; tries < 2; tries++)
    {
        size_t end = (size_t)(vr_half + 1) * VW_HALF;
        size_t p = ((vr_cur > min_off ? vr_cur : min_off) + 63) & ~(size_t)63;
        if (p >= (size_t)vr_half * VW_HALF && p + len <= end)
        {
            vr_cur = p + len;
            *off = p;
            return 1;
        }
        /* this half is full: fence it and move to the other once it is free */
        if (vr_fence[vr_half]) vr_DeleteSync(vr_fence[vr_half]);
        vr_fence[vr_half] = vr_FenceSync(0x9117 /* SYNC_GPU_COMMANDS_COMPLETE */, 0);
        vr_half ^= 1;
        if (vr_fence[vr_half])
        {
            vr_ClientWaitSync(vr_fence[vr_half], 0x1 /* SYNC_FLUSH_COMMANDS_BIT */, ~0ull);
            vr_DeleteSync(vr_fence[vr_half]);
            vr_fence[vr_half] = NULL;
        }
        vr_cur = (size_t)vr_half * VW_HALF;
    }
    return 0;
}

static void vw_begin(unsigned lo, unsigned hi)
{
    vw_active = 0;
    if (!vw_on || !vw_vtx_on || !vw_v.ptr || vw_v.type != 0x1406 /* FLOAT */ || vw_v.size < 3 || hi < lo || hi > 4000000) return;
    vw_init();
    if (hi + 1 > vw_cap) {
        unsigned nc = hi + 1 + 1024;
        float *np = realloc(vw_pos, (size_t)nc * 4 * sizeof(float)), *nn;
        if (!np) return;
        vw_pos = np;
        nn = realloc(vw_nrm, (size_t)nc * 3 * sizeof(float));
        if (!nn) return;
        vw_nrm = nn; vw_cap = nc;
    }
    rc_resolve();
    float m0[16], *m1 = vw_mv1[vw_sp], i0[16], i1[16];
    p_glGetFloatv(0x0BA6 /* MODELVIEW_MATRIX */, m0);
    mat4_inverse(m0, i0); mat4_inverse(m1, i1);
    int vs = vw_v.stride ? vw_v.stride : vw_v.size * 4;
    int ns = vw_n.stride ? vw_n.stride : 12;
    int ws = vw_w.stride ? vw_w.stride : 4;
    int use_n = vw_nrm_on && vw_n.ptr && vw_n.type == 0x1406;
    int use_w = vw_arr_on && vw_w.ptr && vw_w.type == 0x1406;
    for (unsigned i = lo; i <= hi; i++) {
        const float *v = (const float *)((const char *)vw_v.ptr + (size_t)i * vs);
        float x = v[0], y = v[1], z = v[2], w = vw_v.size == 4 ? v[3] : 1.0f;
        float a = use_w ? *(const float *)((const char *)vw_w.ptr + (size_t)i * ws) : vw_cur, b = 1.0f - a;
        float *o = &vw_pos[i * 4];
        for (int r = 0; r < 4; r++)
            o[r] = a * (m0[r]*x + m0[4+r]*y + m0[8+r]*z + m0[12+r]*w) + b * (m1[r]*x + m1[4+r]*y + m1[8+r]*z + m1[12+r]*w);
        if (use_n) {
            const float *n = (const float *)((const char *)vw_n.ptr + (size_t)i * ns);
            float *q = &vw_nrm[i * 3];
            /* normal matrix = inverse transpose: row r of the inverse */
            for (int r = 0; r < 3; r++)
                q[r] = a * (i0[r*4]*n[0] + i0[r*4+1]*n[1] + i0[r*4+2]*n[2]) + b * (i1[r*4]*n[0] + i1[r*4+1]*n[1] + i1[r*4+2]*n[2]);
        }
    }
    static void (*vp)(int, unsigned, int, const void *); static void (*np_)(unsigned, int, const void *);
    static void (*mm)(unsigned); static void (*pm)(void); static void (*li)(void);
    if (!vp) { vp = dlsym(RTLD_NEXT, "glVertexPointer"); np_ = dlsym(RTLD_NEXT, "glNormalPointer");
               mm = dlsym(RTLD_NEXT, "glMatrixMode"); pm = dlsym(RTLD_NEXT, "glPushMatrix"); li = dlsym(RTLD_NEXT, "glLoadIdentity"); }
    size_t n = hi - lo + 1, po, no = 0;
    if (vr_init() && vr_alloc(n * 16, (size_t)lo * 16, &po) && (!use_n || vr_alloc(n * 12, (size_t)lo * 12, &no)))
    {
        memcpy(vr_base + po, &vw_pos[lo * 4], n * 16);
        if (use_n) memcpy(vr_base + no, &vw_nrm[lo * 3], n * 12);
        static void (*geti)(unsigned, int *);
        if (!geti) geti = dlsym(RTLD_NEXT, "glGetIntegerv");
        int bound = 0;
        geti(0x8894 /* ARRAY_BUFFER_BINDING */, &bound);
        vr_BindBuffer(0x8892, vr_buf);
        vp(4, 0x1406, 0, (const void *)(po - (size_t)lo * 16));
        if (use_n) np_(0x1406, 0, (const void *)(no - (size_t)lo * 12));
        vr_BindBuffer(0x8892, (unsigned)bound);
    }
    else
    {
        vp(4, 0x1406, 0, vw_pos);
        if (use_n) np_(0x1406, 0, vw_nrm);
    }
    static void (*gi)(unsigned, int *); if (!gi) gi = dlsym(RTLD_NEXT, "glGetIntegerv");
    static int saved_mode; saved_mode = 0x1700; gi(0x0BA0 /* MATRIX_MODE */, &saved_mode);
    mm(0x1700); pm(); li();
    vw_active = saved_mode;
}
static void vw_end(void)
{
    if (!vw_active) return;
    static void (*vp)(int, unsigned, int, const void *); static void (*np_)(unsigned, int, const void *);
    static void (*mm)(unsigned); static void (*pp)(void);
    if (!vp) { vp = dlsym(RTLD_NEXT, "glVertexPointer"); np_ = dlsym(RTLD_NEXT, "glNormalPointer");
               mm = dlsym(RTLD_NEXT, "glMatrixMode"); pp = dlsym(RTLD_NEXT, "glPopMatrix"); }
    mm(0x1700); pp(); mm((unsigned)vw_active);
    const void *v = vw_v.ptr, *n = vw_n.ptr;
    unsigned va = va_begin(0x8892, &v);
    vp(vw_v.size, vw_v.type, vw_v.stride, v);
    va_unbind(va);
    va = n ? va_begin(0x8892, &n) : 0;
    if (n) np_(vw_n.type, vw_n.stride, n);
    va_unbind(va);
    vw_active = 0;
}
static void vw_range_elements(int count, unsigned type, const void *idx, unsigned *lo, unsigned *hi)
{
    *lo = 0xffffffffu; *hi = 0;
    for (int i = 0; i < count; i++) {
        unsigned v = type == 0x1401 ? ((const unsigned char *)idx)[i] : type == 0x1403 ? ((const unsigned short *)idx)[i] : ((const unsigned *)idx)[i];
        if (v < *lo) *lo = v;
        if (v > *hi) *hi = v;
    }
}

/* Draws into the full frame see a projection narrowed by 4:3 / wide, so the
 * 3D view widens and 2D overlays keep their shape in the middle. With the
 * overlays at the edges, a 2D element lying wholly in the left or right third
 * moves out to that edge. The game's own projection is put back after. */
static float ws_proj[16];

/* The games draw text a glyph or word at a time, so 2D draws on one line that
 * touch are gathered into runs and a draw moves with its whole run as last
 * drawn. Only runs already drawn in the same place move, so text scrolling
 * across stays where the game puts it; runs outlive a second unseen, so
 * blinking text keeps its side. */
typedef struct { float x0, x1, y0, y1; } ws_box;
typedef struct { ws_box last, now; int has_last, seen, unseen, moving; } ws_run;
static ws_run ws_runs[256];
static int ws_nruns;

static int ws_joins(const ws_box *r, const ws_box *b)
{
    float overlap = fminf(r->y1, b->y1) - fmaxf(r->y0, b->y0);
    float gap = fminf(r->y1 - r->y0, b->y1 - b->y0);
    return overlap > 0.5f * gap && b->x0 <= r->x1 + gap && b->x1 >= r->x0 - gap;
}

static void ws_grow(ws_box *r, const ws_box *b)
{
    r->x0 = fminf(r->x0, b->x0);
    r->x1 = fmaxf(r->x1, b->x1);
    r->y0 = fminf(r->y0, b->y0);
    r->y1 = fmaxf(r->y1, b->y1);
}

/* Add a draw to its run and return the run's extent, this frame and last
 * (the whole width when the run is new or sliding). */
static ws_box ws_add_run(ws_box b)
{
    ws_run *r = NULL;
    for (int i = 0; i < ws_nruns && !r; i++)
        if ((ws_runs[i].seen && ws_joins(&ws_runs[i].now, &b)) ||
            (ws_runs[i].has_last && ws_joins(&ws_runs[i].last, &b)))
            r = &ws_runs[i];
    if (!r)
    {
        if (ws_nruns == 256) return b;
        r = &ws_runs[ws_nruns++];
        memset(r, 0, sizeof *r);
    }
    if (r->seen) ws_grow(&r->now, &b);
    else r->now = b;
    r->seen = 1;
    ws_box e = r->now;
    if (r->has_last) ws_grow(&e, &r->last);
    if (!r->has_last || r->moving) e.x0 = -1.0f, e.x1 = 1.0f;
    return e;
}

static void ws_next_frame(void)
{
    int n = 0;
    for (int i = 0; i < ws_nruns; i++)
    {
        ws_run *r = &ws_runs[i];
        if (r->seen)
        {
            float d0 = r->now.x0 - r->last.x0, d1 = r->now.x1 - r->last.x1;
            r->moving = r->has_last && d0 * d1 > 0.0f && fabsf(d0) > 0.004f && fabsf(d1) > 0.004f;
            r->last = r->now;
            r->has_last = 1;
            r->unseen = 0;
        }
        else if (++r->unseen > 60) continue;
        r->seen = 0;
        ws_runs[n++] = *r;
    }
    ws_nruns = n;
}

static void vw_range_elements(int count, unsigned type, const void *idx, unsigned *lo, unsigned *hi);

/* The vertex range an indexed draw uses, its indices read back from a buffer
 * object if one is bound. */
static void ws_index_range(int count, unsigned type, const void *indices, unsigned *lo, unsigned *hi)
{
    static void (*geti)(unsigned, int *), (*sub)(unsigned, long, long, void *);
    static char *copy;
    static size_t copy_size;
    if (!geti)
    {
        geti = dlsym(RTLD_NEXT, "glGetIntegerv");
        sub = (__typeof__(sub))SDL_GL_GetProcAddress("glGetBufferSubData");
    }
    *lo = 1;
    *hi = 0;
    if (count <= 0 || count > 8192) return;
    int buf = 0;
    geti(0x8895 /* ELEMENT_ARRAY_BUFFER_BINDING */, &buf);
    if (buf)
    {
        size_t need = (size_t)count * (type == 0x1401 ? 1 : type == 0x1403 ? 2 : 4);
        if (!sub || (need > copy_size && !(copy = realloc(copy, copy_size = need)))) { copy_size = 0; return; }
        sub(0x8893 /* ELEMENT_ARRAY_BUFFER */, (long)(size_t)indices, (long)need, copy);
        indices = copy;
    }
    if (indices) vw_range_elements(count, type, indices, lo, hi);
}

static int ws_side(const float *p, unsigned lo, unsigned hi, int count, unsigned type, const void *indices)
{
    static void (*get)(unsigned, float *), (*geti)(unsigned, int *);
    if (!get)
    {
        get = dlsym(RTLD_NEXT, "glGetFloatv");
        geti = dlsym(RTLD_NEXT, "glGetIntegerv");
    }
    /* orthographic only, and vertices the CPU can read */
    if (p[3] != 0.0f || p[7] != 0.0f || p[11] != 0.0f || p[15] != 1.0f) return 0;
    if (count) ws_index_range(count, type, indices, &lo, &hi);
    if (!vw_vtx_on || vw_v.type != 0x1406 || vw_v.size < 2 || hi < lo || hi - lo > 4096) return 0;
    int stride = vw_v.stride ? vw_v.stride : vw_v.size * 4;
    const char *base = vw_v.ptr;

    /* Vertices in a buffer object are read back; 2D draws are only a few. */
    static char *copy;
    static size_t copy_size;
    int buf = 0;
    geti(0x8894 /* ARRAY_BUFFER_BINDING */, &buf);
    if (buf)
    {
        static void (*sub)(unsigned, long, long, void *);
        if (!sub) sub = (__typeof__(sub))SDL_GL_GetProcAddress("glGetBufferSubData");
        size_t need = (size_t)(hi - lo) * stride + (size_t)vw_v.size * 4;
        if (!sub || (need > copy_size && !(copy = realloc(copy, copy_size = need)))) return copy_size = 0, 0;
        sub(0x8892 /* ARRAY_BUFFER */, (long)(size_t)vw_v.ptr + (long)lo * stride, (long)need, copy);
        base = copy - (size_t)lo * stride;
    }
    else if (!base) return 0;

    float mv[16], lo_x = 1e9f, hi_x = -1e9f, lo_y = 1e9f, hi_y = -1e9f;
    get(0x0BA6 /* MODELVIEW_MATRIX */, mv);
    for (unsigned i = lo; i <= hi; i++)
    {
        const float *v = (const float *)(base + (size_t)i * stride);
        float z = vw_v.size > 2 ? v[2] : 0.0f, w = vw_v.size > 3 ? v[3] : 1.0f;
        float e[4];
        for (int r = 0; r < 4; r++) e[r] = mv[r] * v[0] + mv[4 + r] * v[1] + mv[8 + r] * z + mv[12 + r] * w;
        float x = p[0] * e[0] + p[4] * e[1] + p[8] * e[2] + p[12] * e[3];
        float y = p[1] * e[0] + p[5] * e[1] + p[9] * e[2] + p[13] * e[3];
        lo_x = fminf(lo_x, x);
        hi_x = fmaxf(hi_x, x);
        lo_y = fminf(lo_y, y);
        hi_y = fmaxf(hi_y, y);
    }
    /* backgrounds span the middle; keep them out of the runs */
    if (hi_x - lo_x > 1.0f && hi_y - lo_y > 0.5f) return 0;
    ws_box run = ws_add_run((ws_box){lo_x, hi_x, lo_y, hi_y});
    lo_x = run.x0;
    hi_x = run.x1;
    return hi_x < -1.0f / 3.0f ? -1 : lo_x > 1.0f / 3.0f ? 1 : 0;
}

static int ws_begin(unsigned lo, unsigned hi, int count, unsigned type, const void *indices)
{
    if (!ws_off || !ws_full || !fb_id) return 0;
    static void (*get)(unsigned, float *), (*load)(const float *), (*mode)(unsigned), (*geti)(unsigned, int *);
    if (!get)
    {
        get = dlsym(RTLD_NEXT, "glGetFloatv");
        load = dlsym(RTLD_NEXT, "glLoadMatrixf");
        mode = dlsym(RTLD_NEXT, "glMatrixMode");
        geti = dlsym(RTLD_NEXT, "glGetIntegerv");
    }
    int cur = 0x1700;
    float p[16], sx = (float)render_width / frame_width();
    geti(0x0BA0 /* MATRIX_MODE */, &cur);
    get(0x0BA7 /* PROJECTION_MATRIX */, ws_proj);
    memcpy(p, ws_proj, sizeof p);
    int side = config_get()->widescreen_hud ? ws_side(p, lo, hi, count, type, indices) : 0;
    for (int c = 0; c < 4; c++) p[c * 4] = p[c * 4] * sx + side * (1.0f - sx) * p[c * 4 + 3];
    mode(0x1701 /* PROJECTION */);
    load(p);
    mode((unsigned)cur);
    return cur;
}

static void ws_end(int cur)
{
    if (!cur) return;
    static void (*load)(const float *), (*mode)(unsigned);
    if (!load)
    {
        load = dlsym(RTLD_NEXT, "glLoadMatrixf");
        mode = dlsym(RTLD_NEXT, "glMatrixMode");
    }
    mode(0x1701);
    load(ws_proj);
    mode((unsigned)cur);
}

/* A projection with a negative determinant (e.g. the games' mirrored -x race
 * projection) reverses the window-space winding, so back-face culling discards
 * the geometry. Pick the effective front face from the live matrix each draw. */
void glDrawRangeElements(unsigned mode, unsigned start, unsigned end, int count, unsigned type, const void *indices)
{
    int ws = ws_begin(start, end, 0, 0, NULL);
    rc_bind();
    if (vw_on) vw_begin(start, end);
    static void (*real)(unsigned,unsigned,unsigned,int,unsigned,const void*) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "glDrawRangeElements");
    unsigned va = va_begin(0x8893 /* ELEMENT_ARRAY_BUFFER */, &indices);
    if (real) real(mode, start, end, count, type, indices);
    va_unbind(va);
    vw_end();
    ws_end(ws);
}
/* Bind the translated shader around draws issued while combiners are on. */
void glDrawArrays(unsigned mode, int first, int count)
{
    int ws = count > 0 ? ws_begin((unsigned)first, (unsigned)(first + count - 1), 0, 0, NULL) : 0;
    rc_bind();
    if (vw_on && count > 0) vw_begin((unsigned)first, (unsigned)(first + count - 1));
    static void (*real)(unsigned, int, int) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "glDrawArrays");
    if (real) real(mode, first, count);
    vw_end();
    ws_end(ws);
}
void glDrawElements(unsigned mode, int count, unsigned type, const void *indices)
{
    int ws = ws_begin(1, 0, count, type, indices);
    rc_bind();
    if (vw_on && count > 0 && indices) { unsigned lo, hi; vw_range_elements(count, type, indices, &lo, &hi); vw_begin(lo, hi); }
    static void (*real)(unsigned, int, unsigned, const void *) = NULL;
    if (!real) real = dlsym(RTLD_NEXT, "glDrawElements");
    unsigned va = va_begin(0x8893 /* ELEMENT_ARRAY_BUFFER */, &indices);
    if (real) real(mode, count, type, indices);
    va_unbind(va);
    vw_end();
    ws_end(ws);
}


