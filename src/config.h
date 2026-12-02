#ifndef CONFIG_H
#define CONFIG_H

/*
 * Runtime display configuration, read once from "gaelco.ini".
 *
 * The Gaelco games always render internally at a fixed resolution
 * (640x480 for Tokyo Cop). This lets the operator pick the real
 * window / fullscreen resolution; graphics.c scales that fixed render
 * up to the chosen output size, letterboxed to keep its aspect ratio
 * unless aspect_ratio is stretch.
 *
 * gaelco.ini is looked for next to the game executable first, then in
 * the current working directory. Example:
 *
 *     [display]
 *     fullscreen = 1
 *     width      = 1280
 *     height     = 960
 *     integer_scale = 0
 *     render_scale = 1
 *     filter = bilinear
 *     aspect_ratio = 16:9
 *     widescreen_hud = edges
 *     screenshot_dir = /path/to/screenshots
 *
 *     [controls]
 *     force_feedback = 100
 */

/* How the finished frame is scaled to the screen. */
enum
{
    FILTER_BILINEAR,
    FILTER_NEAREST,
    FILTER_SHARP,  /* sharp bilinear: whole-pixel scale, blended edges */
    FILTER_FSR,    /* AMD FidelityFX Super Resolution 1 (EASU + RCAS) */
    FILTER_CRT,    /* scanlines and an aperture grille */
};

typedef struct
{
    int fullscreen;    /* 0 = windowed, 1 = borderless fullscreen desktop */
    int width;         /* output window width  (windowed only)            */
    int height;        /* output window height (windowed only)            */
    int render_width;  /* internal resolution the game renders at         */
    int render_height;
    int stretch;       /* 1 = stretch the 4:3 picture to fill the output  */
    int integer_scale; /* 1 = snap the letterbox scale to whole integers  */
    int render_scale;  /* internal resolution multiplier, 0 = fit output   */
    int filter;        /* FILTER_*                                         */
    double aspect;     /* widened frame aspect: 0 = the game's own 4:3, -1 = the screen's */
    int widescreen_hud; /* 1 = move edge overlays out to the wider frame   */
    int crt_scanline;  /* crt filter strengths in %                        */
    int crt_mask;
    int crt_glow;
    int crt_curvature;
    int force_feedback; /* motor/vibration strength in %, 0 = off          */
    char screenshot_dir[512]; /* F12 screenshots, empty = ~/Pictures/gaelco-loader */
} gaelco_config_t;

/* Parse gaelco.ini. Safe to call repeatedly; only the first call works. */
void config_load(void);

/* Never NULL after the first config_load() (or even before - returns
 * the built-in defaults). */
const gaelco_config_t *config_get(void);

#endif
