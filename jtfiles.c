/*
 * jtfiles — a small, zen-styled file manager for Wayland.
 *
 * Wayland + xdg-shell + cairo + Pango. No X11, no GTK, no Qt.
 * Icons are drawn in code with Cairo/Pango and follow the live accent.
 * Image/video thumbnails are rendered with ffmpeg and PDFs with poppler,
 * straight into Cairo.
 *
 *   make
 *   ./jtfiles
 *   ./jtfiles '#378484'              (optional accent override)
 *   ./jtfiles rainbow                (cycle the accent colours)
 *   ./jtfilesctl accent '#378484'    (change accent while running)
 *   ./jtfilesctl rainbow [on|off|toggle]  (toggle if omitted)
 *
 * Controls:
 *   Click / double-click     select / open
 *   Mount (polkit)           the drive opens automatically once mounted
 *   Right-click              Windows 10 classic context menu
 *   Ctrl+C / X / V           copy / cut / paste (progress window)
 *   Delete / F2              move to Trash / rename
 *   Ctrl+L                   edit the location field
 *   Alt+Left / Alt+Right     back / forward
 *   Up / Down / Home / End   move the selection
 *   Ctrl+H                   show hidden files
 *   Ctrl+E                   toggle icon / list view
 *   Esc                      close a menu or dialog
 *
 * Palette from ~/JTLab/config.h (mirrored locally like the other JT apps):
 *   bg #030303, fg #FFFFFF, borders #404040,
 *   accent #E8A03C (overridable), success #66B366, font Liberation.
 */

#define _GNU_SOURCE

#include <cairo/cairo.h>
#include <pango/pangocairo.h>
#include <gio/gio.h>
#include <gio/gdesktopappinfo.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <poppler/glib/poppler.h>
#include <archive.h>
#include <archive_entry.h>
#include <udisks/udisks.h>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "xdg-shell-client-protocol.h"
#include "xdg-decoration-client-protocol.h"
#include "xdg-toplevel-icon-client-protocol.h"
#include "cursor-shape-client-protocol.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <limits.h>
#include <math.h>
#include <sys/inotify.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/*  Look & feel                                                        */
/* ------------------------------------------------------------------ */

/* Fallback interface font; /etc/jt/fonts.conf overrides it when present. */
#define FONT_FAMILY_DEFAULT "Monospace"
static char g_font_family[128] = FONT_FAMILY_DEFAULT;

#define DESIGN_W 1120.0
#define DESIGN_H 720.0
#define MIN_W 680.0
#define MIN_H 460.0

#define TOOLBAR_H 56.0
#define SIDEBAR_W 216.0
#define STATUS_H 30.0

/* Sidebar hover animation slots. Quick Access rows occupy 0..39, drive rows
 * start at SIDE_HOV_DRIVE (40 + drive index). */
#define SIDE_HOV_DRIVE 40
#define SIDE_HOV_COUNT (SIDE_HOV_DRIVE + 48)
#define COLHEAD_H 30.0
#define ROW_H 28.0

/* Search field: half a blink period, plus hard bounds for the query-driven
 * recursive walk so a huge tree cannot lock the UI thread. */
#define CARET_HALF_S      0.5
#define SEARCH_ROW_H      56.0          /* two normal list rows */
#define SEARCH_SCROLL_GUTTER 8.0         /* gap before the list-view scrollbar */
#define SCROLLBAR_W       8.0
#define SCROLLBAR_RIGHT_PAD 4.0
#define SEARCH_MAX_RESULTS 4096
#define SEARCH_MAX_VISITED 100000
#define SEARCH_MAX_DEPTH  24
#define SEARCH_KEEP_MAX   256
#define SEARCH_SPIN_TICK_MS 33          /* ~30fps spinner, gentle on one core */
#define SEARCH_SPIN_RPS    0.9          /* revolutions per second */

/* Post-transfer selection lap: same timing and geometry as jtwpi. */
#define SEL_LAP_MS       900.0
#define SEL_LAP_TICK_MS  16
#define SEL_LAP_WIDTH    3.0
#define SEL_LAP_MIN_SEG  14.0
#define SEL_LAP_MAX_SEG  48.0

/* Shared appearance toggle for the accent-border laps (see jtlabwc). */
#define APPEARANCE_CONFIG "appearance.conf"

#define ICON_CACHE_MAX 192
#define THUMB_CACHE_MAX 256
#define THUMB_QUEUE_MAX 128
/* When more images are on screen than fit in the cache, only turn over this
 * many in-view thumbnails per paint.  Evicting all of them each frame made
 * thumbnails and fallback icons alternate every repaint. */
#define THUMB_NEW_PER_FRAME 4
#define COUNT_CACHE_MAX 64
/* Folder-size measuring runs on its own workers (see the size subsystem). */
#define SIZE_QUEUE_MAX 256
#define SIZE_WORKERS 3
#define SIZE_PARTIAL_SEC 0.2
#define SIZE_SORT_PREQUEUE 16
#define SIZE_DEBOUNCE_SEC 0.12

#define C_BG        0x030303
#define C_BG_TOP    0x070708
#define C_SIDEBAR   0x060607
#define C_FG        0xFFFFFF
#define C_DIM       0x8C8C8C
#define C_FAINT     0x5C5C5C
#define C_BORDER    0x404040
#define C_CARD      0x0F1011
#define C_CARD_TOP  0x131416
#define C_TRACK     0x1A1A1C
#define C_GREEN     0x66B366
#define C_DANGER    0xE0685E

static unsigned accent_rgb = 0xE8A03C;
static unsigned accent_hi_rgb = 0xF2B25C;
static unsigned accent_lo_rgb = 0xCE8A2F;
static unsigned on_accent_rgb = 0x14100A;
/* Rainbow mode cycles the accent; the base colour is restored when it is
 * switched off so an explicit accent is never lost. */
static unsigned accent_base_rgb = 0xE8A03C;
static int rainbow_mode = 0;
static double rainbow_start = 0.0;
#define C_ACCENT    accent_rgb
#define C_ACCENT_HI accent_hi_rgb
#define C_ACCENT_LO accent_lo_rgb
#define C_ON_ACCENT on_accent_rgb

#define PI 3.14159265358979323846
#define R_(h) ((((h) >> 16) & 0xFF) / 255.0)
#define G_(h) ((((h) >> 8) & 0xFF) / 255.0)
#define B_(h) (((h) & 0xFF) / 255.0)

static void rgba(cairo_t *cr, unsigned hex, double a)
{
    cairo_set_source_rgba(cr, R_(hex), G_(hex), B_(hex), a);
}

static void rounded_rect_path(cairo_t *cr, double x, double y,
                              double w, double h, double r, int new_path)
{
    double d = 2.0 * r;
    if (d > w) d = w;
    if (d > h) d = h;
    r = d / 2.0;
    if (new_path) {
        cairo_new_path(cr);
        cairo_move_to(cr, x + r, y);
    } else {
        cairo_new_sub_path(cr);
    }
    cairo_arc(cr, x + w - r, y + r, r, -PI / 2.0, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, PI / 2.0);
    cairo_arc(cr, x + r, y + h - r, r, PI / 2.0, PI);
    cairo_arc(cr, x + r, y + r, r, PI, 3.0 * PI / 2.0);
    cairo_close_path(cr);
}

static void rounded_rect(cairo_t *cr, double x, double y,
                         double w, double h, double r)
{
    rounded_rect_path(cr, x, y, w, h, r, 0);
}

/* ---- dithered gradients ---------------------------------------------- */

/* The window background gradient (C_BG_TOP #070708 -> C_BG #030303) spans
 * only 4-5 distinct 8-bit values per channel over the full window height,
 * and wl_shm buffers are 8-bit, so a plain Cairo gradient quantizes into
 * ~150px-tall horizontal bands with hard edges between them (the accent
 * glows band into concentric rings the same way). Extra Cairo colour stops
 * cannot fix this: the destination is still 8-bit.
 *
 * Ordered (Bayer) dithering can: add a <1 LSB threshold that varies per
 * pixel before quantizing, and neighbouring pixels split between the two
 * adjacent values in proportion to the ideal (sub-LSB) colour. The eye
 * averages the +-1 LSB grain back to the intended colour, so the ramp
 * reads as smooth instead of striped. The threshold is shared by all
 * channels of a pixel, so the grain is neutral rather than coloured. */
static const unsigned char bayer8[64] = {
     0, 32,  8, 40,  2, 34, 10, 42,
    48, 16, 56, 24, 50, 18, 58, 26,
    12, 44,  4, 36, 14, 46,  6, 38,
    60, 28, 52, 20, 62, 30, 54, 22,
     3, 35, 11, 43,  1, 33,  9, 41,
    51, 19, 59, 27, 49, 17, 57, 25,
    15, 47,  7, 39, 13, 45,  5, 37,
    63, 31, 55, 23, 61, 29, 53, 21
};

/* Fill an opaque ARGB32 surface (in device pixels) with a vertical,
 * dithered gradient from top to bottom. Written straight into the pixel
 * data: a gradient row depends only on its threshold pattern, so each row
 * is just 8 precomputed pixels repeated across the width. */
static void bg_gradient_fill(cairo_surface_t *surf, int w, int h,
                             unsigned top, unsigned bottom)
{
    if (!surf || w <= 0 || h <= 0) return;
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) return;
    cairo_surface_flush(surf);
    unsigned char *data = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    if (!data || stride < w * 4) return;

    int tr = (int)((top >> 16) & 0xFF), tg = (int)((top >> 8) & 0xFF);
    int tb = (int)(top & 0xFF);
    int br = (int)((bottom >> 16) & 0xFF), bgc = (int)((bottom >> 8) & 0xFF);
    int bb = (int)(bottom & 0xFF);

    for (int y = 0; y < h; y++) {
        double t = ((double)y + 0.5) / (double)h;
        /* Ideal colour for this row, scaled by 64 (the Bayer range). */
        int r64 = (int)lround((tr + (br - tr) * t) * 64.0);
        int g64 = (int)lround((tg + (bgc - tg) * t) * 64.0);
        int b64 = (int)lround((tb + (bb - tb) * t) * 64.0);
        const unsigned char *brow = &bayer8[(y & 7) << 3];
        uint32_t px[8];
        for (int i = 0; i < 8; i++) {
            int thr = brow[i];
            uint32_t r = (uint32_t)((r64 + thr) >> 6);
            uint32_t g = (uint32_t)((g64 + thr) >> 6);
            uint32_t b = (uint32_t)((b64 + thr) >> 6);
            px[i] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
        uint32_t *row = (uint32_t *)(data + (size_t)y * (size_t)stride);
        for (int x = 0; x < w; x++)
            row[x] = px[x & 7];
    }
    cairo_surface_mark_dirty(surf);
}

/* The dithered background depends only on the target size, so render it
 * once into a cached surface and blit that on later frames. */
static cairo_surface_t *g_bg_surface;
static int g_bg_surface_w, g_bg_surface_h;
static double g_bg_scale;

/* Ambient glow, baked into the background cache (defined with the glow
 * helpers below). */
static cairo_surface_t *g_ambient_glow;
static void glow_ensure(void);
static cairo_surface_t *glow_scaled_get(cairo_surface_t *s, int px);

static void bg_cache_invalidate(void)
{
    if (g_bg_surface) {
        cairo_surface_destroy(g_bg_surface);
        g_bg_surface = NULL;
    }
    g_bg_surface_w = g_bg_surface_h = 0;
    g_bg_scale = 0.0;
}

static void bg_gradient_paint(cairo_t *cr, double scale)
{
    cairo_surface_t *target = cairo_get_target(cr);
    int w = cairo_image_surface_get_width(target);
    int h = cairo_image_surface_get_height(target);

    if (!g_bg_surface || g_bg_surface_w != w || g_bg_surface_h != h ||
        g_bg_scale != scale) {
        /* May itself invalidate this cache (accent change), so run it before
         * the new surface exists. */
        glow_ensure();
        bg_cache_invalidate();
        g_bg_surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
        bg_gradient_fill(g_bg_surface, w, h, C_BG_TOP, C_BG);
        g_bg_surface_w = w;
        g_bg_surface_h = h;
        g_bg_scale = scale;
        /* The ambient glow is the first thing painted over the background on
         * every frame, so composite it here once: two full-window paints
         * collapse into one. Content is drawn on top exactly as before. */
        cairo_t *bcr = cairo_create(g_bg_surface);
        double cx = SIDEBAR_W * scale + (w - SIDEBAR_W * scale) * 0.62;
        double cy = 120.0 * scale;
        int px = (int)lround(2.0 * 520.0 * scale);
        cairo_surface_t *glow = px > 0 ? glow_scaled_get(g_ambient_glow, px)
                                      : NULL;
        if (glow) {
            cairo_set_source_surface(bcr, glow, cx - px / 2.0,
                                     cy - px / 2.0);
            cairo_paint(bcr);
        }
        cairo_destroy(bcr);
    }

    cairo_save(cr);
    cairo_identity_matrix(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(cr, g_bg_surface, 0, 0);
    cairo_paint(cr);
    cairo_restore(cr);
}

/* ---- jtsettings-style soft background glows ------------------------ */

#define JT_GLOW_SIZE 256

static cairo_surface_t *g_sidebar_glow;
static unsigned g_glow_accent;

/* Radial glow rendered pixel-by-pixel with the same Bayer dithering as
 * bg_gradient_fill(): its peak alpha is only a few 8-bit steps spread over
 * hundreds of pixels, so a plain Cairo radial gradient rings into visible
 * concentric bands when painted over the (near-black) background. The
 * falloff reproduces the old Cairo radial pattern: flat a0 inside the
 * inner radius, then piecewise-linear to amid (at t=0.55, if given) and
 * to 0 at the outer radius. */
static cairo_surface_t *glow_make(int size, double inner_ratio,
                                  unsigned rgb, double a0, double amid)
{
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                    size, size);
    if (cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) return s;
    cairo_surface_flush(s);
    unsigned char *data = cairo_image_surface_get_data(s);
    int stride = cairo_image_surface_get_stride(s);
    if (!data || stride < size * 4) return s;

    double c = size / 2.0;
    double r0 = c * inner_ratio, r1 = c;
    int sr = (int)((rgb >> 16) & 0xFF), sg = (int)((rgb >> 8) & 0xFF);
    int sb = (int)(rgb & 0xFF);

    for (int y = 0; y < size; y++) {
        double dy = (y + 0.5) - c;
        const unsigned char *brow = &bayer8[(y & 7) << 3];
        uint32_t *row = (uint32_t *)(data + (size_t)y * (size_t)stride);
        for (int x = 0; x < size; x++) {
            double dx = (x + 0.5) - c;
            double t = (hypot(dx, dy) - r0) / (r1 - r0);
            if (t < 0.0) t = 0.0;
            else if (t > 1.0) t = 1.0;
            double a;
            if (amid >= 0.0)
                a = t < 0.55 ? a0 + (amid - a0) * (t / 0.55)
                             : amid * (1.0 - (t - 0.55) / 0.45);
            else
                a = a0 * (1.0 - t);
            if (a <= 0.0) {
                row[x] = 0;
                continue;
            }
            /* <1 LSB Bayer threshold, shared by alpha and colour so the
             * premultiplied result stays valid (channel <= alpha). */
            double thr = brow[x & 7] / 64.0;
            uint32_t qa = (uint32_t)(a * 255.0 + thr);
            uint32_t qr = (uint32_t)(sr * a + thr);
            uint32_t qg = (uint32_t)(sg * a + thr);
            uint32_t qb = (uint32_t)(sb * a + thr);
            if (qa > 255u) qa = 255u;
            if (qr > qa) qr = qa;
            if (qg > qa) qg = qa;
            if (qb > qa) qb = qa;
            row[x] = (qa << 24) | (qr << 16) | (qg << 8) | qb;
        }
    }
    cairo_surface_mark_dirty(s);
    return s;
}

static void glow_cache_clear(void);

static void glow_destroy(void)
{
    if (g_ambient_glow) {
        cairo_surface_destroy(g_ambient_glow);
        g_ambient_glow = NULL;
    }
    if (g_sidebar_glow) {
        cairo_surface_destroy(g_sidebar_glow);
        g_sidebar_glow = NULL;
    }
    glow_cache_clear();
    bg_cache_invalidate();
}

static void glow_ensure(void)
{
    if (g_glow_accent == accent_rgb && g_ambient_glow && g_sidebar_glow)
        return;
    glow_destroy();
    g_ambient_glow = glow_make(JT_GLOW_SIZE, 30.0 / 520.0,
                               accent_rgb, 0.035, -1.0);
    g_sidebar_glow = glow_make(JT_GLOW_SIZE, 8.0 / 260.0,
                               accent_rgb, 0.075, 0.018);
    g_glow_accent = accent_rgb;
}

/* Upscaling the dithered glow with a bilinear filter dominates the paint
 * cost, so each (source, device size) pair is scaled once into a cached
 * surface and painted 1:1 on later frames. */
#define GLOW_CACHE 4
static struct {
    cairo_surface_t *src;
    cairo_surface_t *scaled;
    int px;
} g_glow_cache[GLOW_CACHE];
static int g_glow_cache_next;

static void glow_cache_clear(void)
{
    for (int i = 0; i < GLOW_CACHE; i++) {
        if (g_glow_cache[i].scaled)
            cairo_surface_destroy(g_glow_cache[i].scaled);
        memset(&g_glow_cache[i], 0, sizeof g_glow_cache[i]);
    }
    g_glow_cache_next = 0;
}

static cairo_surface_t *glow_scaled_get(cairo_surface_t *s, int px)
{
    for (int i = 0; i < GLOW_CACHE; i++)
        if (g_glow_cache[i].src == s && g_glow_cache[i].px == px)
            return g_glow_cache[i].scaled;
    int size = cairo_image_surface_get_width(s);
    if (size <= 0 || px <= 0) return NULL;
    cairo_surface_t *sc = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                    px, px);
    if (cairo_surface_status(sc) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(sc);
        return NULL;
    }
    cairo_t *scr = cairo_create(sc);
    cairo_scale(scr, (double)px / (double)size, (double)px / (double)size);
    cairo_set_source_surface(scr, s, 0.0, 0.0);
    cairo_pattern_set_filter(cairo_get_source(scr), CAIRO_FILTER_BILINEAR);
    cairo_paint(scr);
    cairo_destroy(scr);

    int slot = g_glow_cache_next;
    g_glow_cache_next = (g_glow_cache_next + 1) % GLOW_CACHE;
    if (g_glow_cache[slot].scaled)
        cairo_surface_destroy(g_glow_cache[slot].scaled);
    g_glow_cache[slot].src = s;
    g_glow_cache[slot].scaled = sc;
    g_glow_cache[slot].px = px;
    return sc;
}

static void glow_paint(cairo_t *cr, cairo_surface_t *s,
                       double cx, double cy, double radius)
{
    if (!s) return;
    int size = cairo_image_surface_get_width(s);
    if (size <= 0) return;
    cairo_matrix_t m;
    cairo_get_matrix(cr, &m);
    double scale = m.xx;
    if (!(scale > 0.0)) scale = 1.0;
    int px = (int)lround(2.0 * radius * scale);
    if (px < 1) return;
    cairo_surface_t *scaled = glow_scaled_get(s, px);
    if (!scaled) return;
    /* Paint in device space: the cached surface already carries the scale. */
    cairo_save(cr);
    cairo_identity_matrix(cr);
    cairo_set_source_surface(cr, scaled, cx * scale - px / 2.0,
                             cy * scale - px / 2.0);
    cairo_paint(cr);
    cairo_restore(cr);
}

static void ui_card_fill(cairo_t *cr, double x, double y,
                         double w, double h, double r)
{
    cairo_pattern_t *p = cairo_pattern_create_linear(x, y, x, y + h);
    cairo_pattern_add_color_stop_rgba(p, 0.0,
        R_(C_CARD_TOP), G_(C_CARD_TOP), B_(C_CARD_TOP), 0.96);
    cairo_pattern_add_color_stop_rgba(p, 1.0,
        R_(0x0A0A0C), G_(0x0A0A0C), B_(0x0A0A0C), 0.96);
    cairo_set_source(cr, p);
    rounded_rect(cr, x, y, w, h, r);
    cairo_fill(cr);
    cairo_pattern_destroy(p);
    rgba(cr, C_BORDER, 0.42);
    cairo_set_line_width(cr, 1.0);
    rounded_rect(cr, x + 0.5, y + 0.5, w - 1.0, h - 1.0, r - 0.5);
    cairo_stroke(cr);
}

/* Quick Access and file-list selections share this soft accent box. */
static void selected_box(cairo_t *cr, double x, double y, double w, double h)
{
    rgba(cr, C_ACCENT, 0.18);
    rounded_rect(cr, x, y, w, h, 6.0);
    cairo_fill(cr);
}

static double mono_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ---- accent: identical derivation to jtspeedtest ------------------ */

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int accent_parse(const char *s, unsigned *out)
{
    if (!s) return 0;
    if (*s == '#') s++;
    else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    if (strlen(s) != 6) return 0;
    unsigned value = 0;
    for (int i = 0; i < 6; i++) {
        int n = hex_nibble(s[i]);
        if (n < 0) return 0;
        value = (value << 4) | (unsigned)n;
    }
    *out = value;
    return 1;
}

static double accent_linear_channel(unsigned channel)
{
    double v = (double)channel / 255.0;
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

static double accent_luminance(unsigned rgb)
{
    return 0.2126 * accent_linear_channel((rgb >> 16) & 0xFF) +
           0.7152 * accent_linear_channel((rgb >> 8) & 0xFF) +
           0.0722 * accent_linear_channel(rgb & 0xFF);
}

static double accent_contrast(double a, double b)
{
    if (a < b) { double t = a; a = b; b = t; }
    return (a + 0.05) / (b + 0.05);
}

static unsigned accent_ink(unsigned rgb)
{
    const unsigned dark = 0x14100A;
    const unsigned light = 0xF7F5F0;
    double bg = accent_luminance(rgb);
    return accent_contrast(bg, accent_luminance(light)) >
           accent_contrast(bg, accent_luminance(dark)) ? light : dark;
}

static unsigned accent_mix(unsigned rgb, unsigned toward, double amount)
{
    int r1 = (int)((rgb >> 16) & 0xFF), g1 = (int)((rgb >> 8) & 0xFF);
    int b1 = (int)(rgb & 0xFF);
    int r2 = (int)((toward >> 16) & 0xFF), g2 = (int)((toward >> 8) & 0xFF);
    int b2 = (int)(toward & 0xFF);
    int r = (int)lround(r1 + (r2 - r1) * amount);
    int g = (int)lround(g1 + (g2 - g1) * amount);
    int b = (int)lround(b1 + (b2 - b1) * amount);
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    return ((unsigned)r << 16) | ((unsigned)g << 8) | (unsigned)b;
}

/* One full hue wheel every eight seconds, rendered as a saturated RGB
 * triple.  t is seconds since rainbow mode was switched on. */
static unsigned rainbow_color(double t)
{
    double phase = fmod(t, 8.0);
    if (phase < 0.0)
        phase += 8.0;
    double h = phase * 0.75;
    int i = (int)h;
    double f = h - i;
    double q = 1.0 - f;
    double r = 0.0, g = 0.0, b = 0.0;
    switch (i) {
    case 0: r = 1.0; g = f;   b = 0.0; break;
    case 1: r = q;   g = 1.0; b = 0.0; break;
    case 2: r = 0.0; g = 1.0; b = f;   break;
    case 3: r = 0.0; g = q;   b = 1.0; break;
    case 4: r = f;   g = 0.0; b = 1.0; break;
    default:r = 1.0; g = 0.0; b = q;   break;
    }
    return ((unsigned)lround(r * 255.0) << 16) |
           ((unsigned)lround(g * 255.0) << 8) |
           (unsigned)lround(b * 255.0);
}

static void accent_apply(unsigned rgb)
{
    accent_rgb = rgb;
    accent_hi_rgb = accent_mix(rgb, 0xFFFFFF, 0.16);
    accent_lo_rgb = accent_mix(rgb, 0xFFFFFF, 0.14);
    on_accent_rgb = accent_ink(rgb);
}

static void accent_set(unsigned rgb)
{
    rainbow_mode = 0;   /* an explicit colour takes over */
    accent_base_rgb = rgb;
    accent_apply(rgb);
}

static void rainbow_set(int on, double t)
{
    int was_on = rainbow_mode;
    rainbow_mode = on ? 1 : 0;
    if (rainbow_mode) {
        if (!was_on) {
            rainbow_start = t;
            accent_apply(rainbow_color(0.0));
        }
    } else if (was_on) {
        accent_apply(accent_base_rgb);
    }
}

/* Returns 1 when the displayed colour actually changed. */
static int accent_tick(double t)
{
    if (!rainbow_mode)
        return 0;
    unsigned rgb = rainbow_color(t - rainbow_start);
    if (rgb == accent_rgb)
        return 0;
    accent_apply(rgb);
    return 1;
}

/* Set when --accent/positional color is given on the command line. In that
 * case the config file is not watched, so the override stays in effect. */
static int accent_cli_override;
static time_t accent_conf_mtime;

/* Same system accent file jtgreeter reads at startup, so the first frame
   already uses the scheme-wide color. Command-line args override it. */
#define ACCENT_CONF_PATH "/etc/jt/accent.conf"
/* Same boot flag jtgreeter reads; jtsettings writes it from Appearance. */
#define RAINBOW_CONF_PATH "/etc/jt/rainbow.conf"

/* Read the first accent value from /etc/jt/accent.conf. */
static int accent_read_conf(unsigned *rgb)
{
    FILE *f = fopen(ACCENT_CONF_PATH, "r");
    if (!f) return 0;
    char buf[64];
    int found = 0;
    if (fgets(buf, sizeof buf, f)) {
        char *s = buf;
        while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
        char *e = s + strlen(s);
        while (e > s && (e[-1] == ' ' || e[-1] == '\t' ||
                         e[-1] == '\n' || e[-1] == '\r')) *--e = '\0';
        found = accent_parse(s, rgb);
    }
    fclose(f);
    return found;
}

static void accent_load_default(void)
{
    struct stat st;
    if (stat(ACCENT_CONF_PATH, &st) == 0) accent_conf_mtime = st.st_mtime;
    unsigned rgb;
    if (accent_read_conf(&rgb)) accent_set(rgb);
}

/* Start in the same rainbow state as jtgreeter and JTLab. The accent loaded
 * above becomes the base colour restored by an explicit "rainbow off". */
static void rainbow_load_default(void)
{
    FILE *f = fopen(RAINBOW_CONF_PATH, "r");
    if (!f) return;
    char buf[64];
    if (fgets(buf, sizeof buf, f)) {
        char *nl = strpbrk(buf, "\r\n");
        if (nl) *nl = '\0';
        static const char prefix[] = "rainbow=";
        if (!strncmp(buf, prefix, sizeof(prefix) - 1) &&
            !strcmp(buf + sizeof(prefix) - 1, "on"))
            rainbow_set(1, mono_sec());
    }
    fclose(f);
}

static int accent_cli(int *argc, char **argv)
{
    accent_load_default();
    rainbow_load_default();
    for (int i = 1; i < *argc; i++) {
        const char *value = NULL;
        int consumed = 0;
        if (!strcmp(argv[i], "--rainbow") || !strcmp(argv[i], "rainbow")) {
            rainbow_set(1, mono_sec());
            for (int j = i; j + 1 < *argc; j++) argv[j] = argv[j + 1];
            (*argc)--;
            i--;
            continue;
        }
        if (!strcmp(argv[i], "--accent")) {
            if (i + 1 >= *argc) {
                fprintf(stderr, "%s: --accent requires a color\n", argv[0]);
                return 0;
            }
            value = argv[i + 1];
            consumed = 2;
        } else if (!strncmp(argv[i], "--accent=", 9)) {
            value = argv[i] + 9;
            consumed = 1;
        } else if (argv[i][0] == '#') {
            value = argv[i];
            consumed = 1;
        } else if (i == 1) {
            unsigned candidate;
            if (accent_parse(argv[i], &candidate)) {
                value = argv[i];
                consumed = 1;
            }
        }
        if (!value) continue;
        unsigned rgb;
        if (!accent_parse(value, &rgb)) {
            fprintf(stderr, "%s: invalid accent color '%s' (expected #RRGGBB)\n",
                    argv[0], value);
            return 0;
        }
        accent_set(rgb);
        accent_cli_override = 1;
        for (int j = i; j + consumed < *argc; j++) argv[j] = argv[j + consumed];
        *argc -= consumed;
        i--;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/*  Text                                                               */
/* ------------------------------------------------------------------ */

enum { ALIGN_LEFT, ALIGN_CENTER, ALIGN_RIGHT };

typedef struct { int key; PangoFontDescription *fd; } FontEnt;
#define FONT_CACHE 256
static FontEnt g_fonts[FONT_CACHE];
static int g_font_count;

static PangoFontDescription *font_get(double size, int weight)
{
    /* Whole-pixel sizes only. Fractional sizes make Pango/fontconfig select
       different hinting, which changes the rendered typeface/style. */
    size = ceil(size);
    int key = (int)size * 10000 + weight;
    for (int i = 0; i < g_font_count; i++)
        if (g_fonts[i].key == key) return g_fonts[i].fd;
    PangoFontDescription *fd = pango_font_description_new();
    pango_font_description_set_family(fd, g_font_family);
    pango_font_description_set_style(fd, PANGO_STYLE_NORMAL);
    pango_font_description_set_variant(fd, PANGO_VARIANT_NORMAL);
    pango_font_description_set_stretch(fd, PANGO_STRETCH_NORMAL);
    pango_font_description_set_absolute_size(fd, (int)size * PANGO_SCALE);
    pango_font_description_set_weight(fd, (PangoWeight)weight);
    if (g_font_count < FONT_CACHE) {
        g_fonts[g_font_count].key = key;
        g_fonts[g_font_count].fd = fd;
        g_font_count++;
    }
    return fd;
}

/* Drop every cached description after the family changes; each one embeds the
 * family it was created with. */
static void ell_cache_clear(void);
static void label_cache_clear(void);

static void font_cache_clear(void)
{
    for (int i = 0; i < g_font_count; i++)
        pango_font_description_free(g_fonts[i].fd);
    g_font_count = 0;
    ell_cache_clear();
    label_cache_clear();
}

/* Shared, world-writable interface font written by jtsettings. Accepts
 * "font=", "font_family=" or a bare family name. Returns 1 when a family was
 * found and applied. */
#define FONTS_SYSTEM_CONF "/etc/jt/fonts.conf"

static int fonts_config_load(void)
{
    FILE *f = fopen(FONTS_SYSTEM_CONF, "r");
    if (!f) return 0;

    char line[256];
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        char *end = s + strlen(s);
        while (end > s && (end[-1] == '\n' || end[-1] == '\r' ||
                           end[-1] == ' ' || end[-1] == '\t')) {
            *--end = '\0';
        }
        if (!*s || *s == '#') continue;

        char *eq = strchr(s, '=');
        char *key = "";
        char *value = s;
        if (eq) {
            *eq = '\0';
            key = s;
            value = eq + 1;
            char *key_end = key + strlen(key);
            while (key_end > key && (key_end[-1] == ' ' ||
                                     key_end[-1] == '\t')) {
                *--key_end = '\0';
            }
            while (*value == ' ' || *value == '\t') value++;
        }
        if (!*value) continue;
        if (!*key || !strcasecmp(key, "font") ||
            !strcasecmp(key, "font_family")) {
            snprintf(g_font_family, sizeof g_font_family, "%s", value);
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

static PangoLayout *layout_make(cairo_t *cr, const char *text,
                                double size, int weight, double spacing)
{
    PangoLayout *l = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(l, font_get(size, weight));
    pango_layout_set_text(l, text ? text : "", -1);
    if (spacing > 0.0) {
        PangoAttrList *attrs = pango_attr_list_new();
        pango_attr_list_insert(attrs,
            pango_attr_letter_spacing_new((int)lround(spacing * PANGO_SCALE)));
        pango_layout_set_attributes(l, attrs);
        pango_attr_list_unref(attrs);
    }
    return l;
}

static PangoLayout *text_measure(cairo_t *cr, const char *text, double size,
                                 int weight, double spacing, double *width)
{
    if (!text || !*text) return NULL;
    PangoLayout *l = layout_make(cr, text, size, weight, spacing);
    PangoRectangle logical;
    pango_layout_get_pixel_extents(l, NULL, &logical);
    *width = logical.width;
    return l;
}

static double text_width(cairo_t *cr, const char *text, double size,
                         int weight, double spacing)
{
    double w = 0.0;
    PangoLayout *l = text_measure(cr, text, size, weight, spacing, &w);
    if (!l) return 0.0;
    g_object_unref(l);
    return w;
}

static double text_draw(cairo_t *cr, const char *text, double size, int weight,
                        unsigned hex, double alpha, double x, double y,
                        int align, double spacing)
{
    double w = 0.0;
    PangoLayout *l = text_measure(cr, text, size, weight, spacing, &w);
    if (!l) return 0.0;
    if (align == ALIGN_CENTER) x -= w / 2.0;
    else if (align == ALIGN_RIGHT) x -= w;
    cairo_move_to(cr, x, y);
    rgba(cr, hex, alpha);
    pango_cairo_show_layout(cr, l);
    g_object_unref(l);
    return w;
}

/* Draw text with a dark outline so short file-type labels stay legible
 * on the light card fill. */
static double text_draw_outlined(cairo_t *cr, const char *text, double size,
                                 int weight, unsigned hex, double alpha,
                                 double x, double y, int align, double spacing,
                                 double outline)
{
    double w = 0.0;
    PangoLayout *l = text_measure(cr, text, size, weight, spacing, &w);
    if (!l) return 0.0;
    if (align == ALIGN_CENTER) x -= w / 2.0;
    else if (align == ALIGN_RIGHT) x -= w;
    cairo_save(cr);
    cairo_move_to(cr, x, y);
    pango_cairo_layout_path(cr, l);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.95);
    cairo_set_line_width(cr, outline);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_stroke_preserve(cr);
    rgba(cr, hex, alpha);
    cairo_fill(cr);
    cairo_restore(cr);
    g_object_unref(l);
    return w;
}

/* Ellipsized-label memo. The same rows are re-measured on every repaint
 * (hover, caret, animations, scrolling back), and the linear trim below
 * re-shapes the string once per dropped byte. Caching the exact output of
 * that trim keeps the result byte-identical while making repaints cheap. */
#define ELL_CACHE 256
static struct {
    unsigned long long hash;
    double size;
    double max_w;
    int weight;
    char out[NAME_MAX + 1];
} g_ell_cache[ELL_CACHE];
static int g_ell_cache_next;

static void ell_cache_clear(void)
{
    memset(g_ell_cache, 0, sizeof g_ell_cache);
    g_ell_cache_next = 0;
}

static unsigned long long hash_str(const char *s)
{
    unsigned long long h = 1469598103934665603ULL; /* FNV-1a 64 */
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= 1099511628211ULL;
    }
    return h;
}

static void ui_ellipsize(cairo_t *cr, char *buf, size_t cap, double size,
                         int weight, double max_w)
{
    (void)cap;
    unsigned long long h = hash_str(buf);
    for (int i = 0; i < ELL_CACHE; i++) {
        if (g_ell_cache[i].hash == h && g_ell_cache[i].size == size &&
            g_ell_cache[i].weight == weight && g_ell_cache[i].max_w == max_w) {
            snprintf(buf, cap, "%s", g_ell_cache[i].out);
            return;
        }
    }
    size_t n = strlen(buf);
    if (text_width(cr, buf, size, weight, 0.0) <= max_w) {
        /* Remember the fit as well: most labels are not truncated. */
    } else if (n < 2) {
        return;
    } else {
        while (n > 1 && text_width(cr, buf, size, weight, 0.0) > max_w) {
            buf[n - 1] = '\0';
            n--;
        }
        if (n > 1) {
            buf[n - 1] = '.';
            if (n > 2) buf[n - 2] = '.';
            if (n > 3) buf[n - 3] = '.';
        }
    }
    int slot = g_ell_cache_next;
    g_ell_cache_next = (g_ell_cache_next + 1) % ELL_CACHE;
    if (strlen(buf) < sizeof g_ell_cache[slot].out) {
        g_ell_cache[slot].hash = h;
        g_ell_cache[slot].size = size;
        g_ell_cache[slot].weight = weight;
        g_ell_cache[slot].max_w = max_w;
        snprintf(g_ell_cache[slot].out, sizeof g_ell_cache[slot].out, "%s",
                 buf);
    }
}

/* ------------------------------------------------------------------ */
/*  Built-in icons: drawn with Cairo + Pango, stored in this source     */
/*  No GTK, no icon theme, no external icon assets.                    */
/* ------------------------------------------------------------------ */

enum {
    ICO_FOLDER, ICO_FOLDER_LINK, ICO_HOME, ICO_DESKTOP, ICO_DOWNLOADS,
    ICO_TRASH,
    ICO_FILE, ICO_IMAGE, ICO_VIDEO, ICO_AUDIO, ICO_ARCHIVE,
    ICO_PDF, ICO_CODE, ICO_EXEC, ICO_DISC, ICO_DRIVE,
    ICO_BACK, ICO_FORWARD, ICO_UP, ICO_REFRESH, ICO_SEARCH,
    ICO_LIST, ICO_GRID, ICO_MENU
};

static int icon_kind(const char *n)
{
    if (!strcmp(n, "user-home") || !strcmp(n, "user-home-symbolic") ||
        !strcmp(n, "drive-harddisk-root"))
        return ICO_HOME;
    if (!strcmp(n, "user-desktop"))
        return ICO_DESKTOP;
    if (!strcmp(n, "user-trash") || !strcmp(n, "user-trash-full"))
        return ICO_TRASH;
    if (!strcmp(n, "download") || !strcmp(n, "downloads") ||
        strstr(n, "download"))
        return ICO_DOWNLOADS;
    if (!strcmp(n, "folder-symlink") || strstr(n, "symlink"))
        return ICO_FOLDER_LINK;
    if (!strcmp(n, "folder") || !strncmp(n, "folder-", 7))
        return ICO_FOLDER;
    if (strstr(n, "go-previous") || strstr(n, "back"))
        return ICO_BACK;
    if (strstr(n, "go-next") || strstr(n, "forward"))
        return ICO_FORWARD;
    if (strstr(n, "go-up"))
        return ICO_UP;
    if (strstr(n, "refresh") || strstr(n, "reload"))
        return ICO_REFRESH;
    if (strstr(n, "search"))
        return ICO_SEARCH;
    if (strstr(n, "menu") || strstr(n, "settings") ||
        strstr(n, "preferences"))
        return ICO_MENU;
    if (strstr(n, "view-list") || strstr(n, "list-view"))
        return ICO_LIST;
    if (strstr(n, "view-grid") || strstr(n, "grid-view") ||
        strstr(n, "view-icons"))
        return ICO_GRID;
    if (strstr(n, "drive-") || strstr(n, "harddisk"))
        return ICO_DRIVE;
    if (strstr(n, "cd-image") || strstr(n, "optical") || strstr(n, "disc"))
        return ICO_DISC;
    if (strstr(n, "image"))
        return ICO_IMAGE;
    if (strstr(n, "video"))
        return ICO_VIDEO;
    if (strstr(n, "audio") || strstr(n, "sound"))
        return ICO_AUDIO;
    if (strstr(n, "archive") || strstr(n, "package"))
        return ICO_ARCHIVE;
    if (strstr(n, "pdf"))
        return ICO_PDF;
    if (strstr(n, "executable") || strstr(n, "application-x-desktop"))
        return ICO_EXEC;
    if (strstr(n, "script") || strstr(n, "src") || strstr(n, "chdr") ||
        strstr(n, "html"))
        return ICO_CODE;
    return ICO_FILE;
}

static void icon_accent_fill(cairo_t *cr, double x, double y,
                             double w, double h)
{
    (void)w;
    cairo_pattern_t *p = cairo_pattern_create_linear(x, y, x, y + h);
    cairo_pattern_add_color_stop_rgba(p, 0.0, R_(C_ACCENT_HI),
                                      G_(C_ACCENT_HI), B_(C_ACCENT_HI), 1.0);
    cairo_pattern_add_color_stop_rgba(p, 0.55, R_(C_ACCENT),
                                      G_(C_ACCENT), B_(C_ACCENT), 1.0);
    cairo_pattern_add_color_stop_rgba(p, 1.0, R_(C_ACCENT_LO),
                                      G_(C_ACCENT_LO), B_(C_ACCENT_LO), 1.0);
    cairo_set_source(cr, p);
    cairo_fill(cr);
    cairo_pattern_destroy(p);
}

/* The generic file card matches the folder body exactly. */
#define ICON_BODY_TOP    12.0
#define ICON_BODY_BOTTOM 42.0
#define ICON_BODY_H      (ICON_BODY_BOTTOM - ICON_BODY_TOP)
#define ICON_FILE_LEFT   5.0
#define ICON_FILE_RIGHT  43.0
#define ICON_FILE_TOP    17.0
#define ICON_FILE_BOTTOM 42.0
#define ICON_FILE_H      (ICON_FILE_BOTTOM - ICON_FILE_TOP)

static void icon_file_path(cairo_t *cr)
{
    cairo_new_path(cr);
    cairo_move_to(cr, ICON_FILE_LEFT, ICON_FILE_TOP);
    cairo_line_to(cr, ICON_FILE_RIGHT - 8.0, ICON_FILE_TOP);
    cairo_line_to(cr, ICON_FILE_RIGHT, ICON_FILE_TOP + 8.0);
    cairo_line_to(cr, ICON_FILE_RIGHT, ICON_FILE_BOTTOM);
    cairo_line_to(cr, ICON_FILE_LEFT, ICON_FILE_BOTTOM);
    cairo_close_path(cr);
}

/* The folded top-right corner shared by the small and large file icons. */
static void icon_file_corner(cairo_t *cr)
{
    cairo_new_path(cr);
    cairo_move_to(cr, ICON_FILE_RIGHT - 8.0, ICON_FILE_TOP);
    cairo_line_to(cr, ICON_FILE_RIGHT - 8.0, ICON_FILE_TOP + 8.0);
    cairo_line_to(cr, ICON_FILE_RIGHT, ICON_FILE_TOP + 8.0);
    cairo_close_path(cr);
}

static void icon_file_body(cairo_t *cr, const char *label)
{
    icon_file_path(cr);
    rgba(cr, C_CARD, 1.0);
    cairo_fill_preserve(cr);
    rgba(cr, C_BORDER, 0.85);
    cairo_set_line_width(cr, 1.4);
    cairo_stroke(cr);

    icon_file_corner(cr);
    rgba(cr, C_ACCENT_LO, 0.95);
    cairo_fill(cr);

    rounded_rect(cr, ICON_FILE_LEFT + 3.5, ICON_FILE_TOP, 3.0, ICON_FILE_H, 1.5);
    rgba(cr, C_ACCENT, 0.90);
    cairo_fill(cr);

    if (label && *label)
        text_draw_outlined(cr, label, 9, 700, C_ACCENT, 0.95,
                           25.0, ICON_FILE_BOTTOM - 9.0, ALIGN_CENTER, 0.6,
                           2.8);
}

static void icon_file_type_label(const char *name, char *out, size_t cap,
                                 int big)
{
    *out = '\0';
    if (strstr(name, "pdf")) snprintf(out, cap, "PDF");
    else if (big && strstr(name, "image")) snprintf(out, cap, "IMG");
    else if (big && strstr(name, "video")) snprintf(out, cap, "VID");
    else if (big && (strstr(name, "audio") || strstr(name, "sound")))
        snprintf(out, cap, "AUD");
    else if (strstr(name, "archive") || strstr(name, "package"))
        snprintf(out, cap, "ZIP");
    else if (strstr(name, "executable") || strstr(name, "desktop"))
        snprintf(out, cap, "RUN");
    else if (strstr(name, "script") || strstr(name, "code") ||
             strstr(name, "src") || strstr(name, "chdr"))
        snprintf(out, cap, "</>");
    else if (strstr(name, "html")) snprintf(out, cap, "HTM");
    else if (strstr(name, "text")) snprintf(out, cap, "TXT");
    else snprintf(out, cap, "FILE");
}

static void icon_file_label(const char *name, char *out, size_t cap)
{
    icon_file_type_label(name, out, cap, 0);
}

static void icon_folder_pocket(cairo_t *cr)
{
    rounded_rect(cr, 5.0, 17.0, 38.0, 25.0, 4.0);
    icon_accent_fill(cr, 5.0, 17.0, 38.0, 25.0);
    rounded_rect(cr, 5.6, 17.6, 36.8, 23.8, 3.6);
    rgba(cr, C_ACCENT_LO, 0.9);
    cairo_set_line_width(cr, 1.1);
    cairo_stroke(cr);
}

static void icon_folder_body(cairo_t *cr)
{
    rounded_rect(cr, 5.0, 12.0, 18.0, 8.0, 2.5);
    rgba(cr, C_ACCENT_HI, 0.95);
    cairo_fill(cr);
    icon_folder_pocket(cr);
}

/* Folder shown while a drag hovers over it: the tab lifts into an open lid.
 * At open=0 the geometry is identical to icon_folder_body(). */
static void icon_folder_body_open(cairo_t *cr, double open)
{
    if (open <= 0.0) {
        icon_folder_body(cr);
        return;
    }
    if (open > 1.0) open = 1.0;

    icon_folder_pocket(cr);

    /* Dark inner lip makes the open folder readable at small list sizes. */
    rounded_rect(cr, 7.0, 18.4, 34.0, 4.4, 2.2);
    rgba(cr, C_ACCENT_LO, 0.78);
    cairo_fill(cr);

    cairo_save(cr);
    cairo_translate(cr, 5.0, 17.0);
    cairo_rotate(cr, -0.62 * open);
    rounded_rect(cr, 0.0, -5.0, 18.0, 8.0, 2.5);
    rgba(cr, C_ACCENT_HI, 0.98);
    cairo_fill(cr);
    rounded_rect(cr, 0.4, -4.6, 17.2, 7.2, 2.2);
    rgba(cr, C_ACCENT_LO, 0.80);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);
    cairo_restore(cr);
}

static void icon_home_glyph(cairo_t *cr)
{
    rgba(cr, C_ON_ACCENT, 0.88);
    cairo_set_line_width(cr, 2.4);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_move_to(cr, 16.0, 31.0);
    cairo_line_to(cr, 24.0, 23.0);
    cairo_line_to(cr, 32.0, 31.0);
    cairo_stroke(cr);
    rounded_rect(cr, 19.0, 30.0, 10.0, 9.0, 1.5);
    cairo_fill(cr);
}

static void icon_desktop_glyph(cairo_t *cr)
{
    rgba(cr, C_ON_ACCENT, 0.88);
    rounded_rect(cr, 17.0, 24.0, 16.0, 11.0, 2.0);
    cairo_fill(cr);
    rgba(cr, C_ACCENT_LO, 1.0);
    rounded_rect(cr, 18.5, 25.5, 13.0, 8.0, 1.0);
    cairo_fill(cr);
    rgba(cr, C_ON_ACCENT, 0.88);
    cairo_set_line_width(cr, 2.0);
    cairo_move_to(cr, 22.0, 39.0);
    cairo_line_to(cr, 28.0, 39.0);
    cairo_move_to(cr, 25.0, 35.5);
    cairo_line_to(cr, 25.0, 39.0);
    cairo_stroke(cr);
}

static void icon_downloads_glyph(cairo_t *cr)
{
    rgba(cr, C_ON_ACCENT, 0.90);
    cairo_set_line_width(cr, 2.4);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, 24.0, 25.5);
    cairo_line_to(cr, 24.0, 33.0);
    cairo_move_to(cr, 20.0, 29.5);
    cairo_line_to(cr, 24.0, 33.5);
    cairo_line_to(cr, 28.0, 29.5);
    cairo_stroke(cr);
    rounded_rect(cr, 17.5, 36.0, 13.0, 3.0, 1.5);
    cairo_fill(cr);
}

/* A waste-bin glyph drawn inside a 48x48 icon canvas. Shared by the small
 * sidebar icon and the large-view plate. */
static void icon_trash_glyph(cairo_t *cr)
{
    /* Drawn to the same vertical span as the folder body (y 12..42) and
     * twice the width, so it fills the same footprint as the folder icons. */
    cairo_new_path(cr);
    rgba(cr, C_ACCENT, 0.95);
    cairo_set_line_width(cr, 2.6);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    /* Handle and lid. */
    cairo_move_to(cr, 18.0, 12.0);
    cairo_line_to(cr, 18.0, 15.0);
    cairo_line_to(cr, 30.0, 15.0);
    cairo_line_to(cr, 30.0, 12.0);
    cairo_move_to(cr, 6.0, 16.5);
    cairo_line_to(cr, 42.0, 16.5);
    cairo_stroke(cr);
    /* Bin body, tapered toward the base. */
    cairo_move_to(cr, 10.0, 20.0);
    cairo_line_to(cr, 38.0, 20.0);
    cairo_line_to(cr, 33.0, 42.0);
    cairo_line_to(cr, 15.0, 42.0);
    cairo_close_path(cr);
    cairo_stroke(cr);
    cairo_move_to(cr, 20.0, 24.0);
    cairo_line_to(cr, 21.0, 38.0);
    cairo_move_to(cr, 28.0, 24.0);
    cairo_line_to(cr, 27.0, 38.0);
    cairo_stroke(cr);
}

static void icon_link_badge(cairo_t *cr)
{
    cairo_save(cr);
    cairo_translate(cr, 37.0, 35.0);
    cairo_rotate(cr, -0.55);
    rounded_rect(cr, -8.0, -2.5, 16.0, 5.0, 2.5);
    rgba(cr, C_CARD, 1.0);
    cairo_fill(cr);
    rounded_rect(cr, -8.0, -2.5, 16.0, 5.0, 2.5);
    rgba(cr, C_ACCENT_HI, 0.95);
    cairo_set_line_width(cr, 1.2);
    cairo_stroke(cr);
    cairo_restore(cr);
}

static void icon_chevron(cairo_t *cr, int kind)
{
    rgba(cr, C_ACCENT, 0.95);
    cairo_set_line_width(cr, 3.2);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    if (kind == ICO_BACK) {
        cairo_move_to(cr, 29.0, 14.0);
        cairo_line_to(cr, 19.0, 24.0);
        cairo_line_to(cr, 29.0, 34.0);
    } else if (kind == ICO_FORWARD) {
        cairo_move_to(cr, 19.0, 14.0);
        cairo_line_to(cr, 29.0, 24.0);
        cairo_line_to(cr, 19.0, 34.0);
    } else {
        cairo_move_to(cr, 14.0, 29.0);
        cairo_line_to(cr, 24.0, 19.0);
        cairo_line_to(cr, 34.0, 29.0);
    }
    cairo_stroke(cr);
}

static void icon_refresh(cairo_t *cr)
{
    rgba(cr, C_ACCENT, 0.95);
    cairo_set_line_width(cr, 3.0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_arc(cr, 24.0, 24.0, 11.0, 0.55, 5.35);
    cairo_stroke(cr);
    cairo_move_to(cr, 31.5, 11.5);
    cairo_line_to(cr, 36.5, 10.0);
    cairo_line_to(cr, 35.0, 15.0);
    cairo_close_path(cr);
    cairo_fill(cr);
}

static void icon_menu(cairo_t *cr)
{
    rgba(cr, C_ACCENT, 0.95);
    cairo_set_line_width(cr, 3.0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    for (int i = 0; i < 3; i++) {
        cairo_move_to(cr, 15.0, 17.0 + (double)i * 7.0);
        cairo_line_to(cr, 33.0, 17.0 + (double)i * 7.0);
        cairo_stroke(cr);
    }
}

static void icon_search(cairo_t *cr)
{
    rgba(cr, C_ACCENT, 0.95);
    cairo_set_line_width(cr, 3.0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_arc(cr, 21.0, 21.0, 10.0, 0.0, 2.0 * PI);
    cairo_stroke(cr);
    cairo_move_to(cr, 28.5, 28.5);
    cairo_line_to(cr, 38.0, 38.0);
    cairo_stroke(cr);
}

static void icon_view(cairo_t *cr, int grid)
{
    rgba(cr, C_ACCENT, 0.95);
    cairo_set_line_width(cr, 2.2);
    if (grid) {
        for (int row = 0; row < 2; row++) {
            for (int col = 0; col < 2; col++) {
                rounded_rect(cr, 11.0 + col * 14.0, 12.0 + row * 13.0,
                             10.0, 9.0, 2.0);
                cairo_fill(cr);
            }
        }
    } else {
        for (int i = 0; i < 3; i++) {
            double y = 14.0 + i * 9.0;
            rounded_rect(cr, 11.0, y, 4.0, 4.0, 1.0);
            cairo_fill(cr);
            cairo_move_to(cr, 20.0, y + 2.0);
            cairo_line_to(cr, 37.0, y + 2.0);
            cairo_stroke(cr);
        }
    }
}

static void icon_drive(cairo_t *cr)
{
    cairo_save(cr);
    cairo_translate(cr, 0.0, ICON_BODY_TOP);
    cairo_scale(cr, 1.0, ICON_BODY_H / (37.0 - 12.5));
    cairo_translate(cr, 0.0, -12.5);

    rounded_rect(cr, 7.0, 16.0, 34.0, 21.0, 5.0);
    rgba(cr, C_CARD, 1.0);
    cairo_fill_preserve(cr);
    rgba(cr, C_BORDER, 0.9);
    cairo_set_line_width(cr, 1.3);
    cairo_stroke(cr);

    rounded_rect(cr, 9.5, 12.5, 29.0, 9.0, 4.5);
    icon_accent_fill(cr, 9.5, 12.5, 29.0, 9.0);

    rgba(cr, C_BORDER, 0.7);
    cairo_set_line_width(cr, 1.0);
    cairo_move_to(cr, 12.0, 31.0);
    cairo_line_to(cr, 24.0, 31.0);
    cairo_stroke(cr);
    rgba(cr, C_GREEN, 0.95);
    cairo_arc(cr, 35.0, 32.0, 1.7, 0.0, 2.0 * PI);
    cairo_fill(cr);

    cairo_restore(cr);
}

static void icon_disc(cairo_t *cr)
{
    cairo_arc(cr, 24.0, 27.0, 15.0, 0.0, 2.0 * PI);
    icon_accent_fill(cr, 9.0, 12.0, 30.0, 30.0);
    cairo_arc(cr, 24.0, 27.0, 5.0, 0.0, 2.0 * PI);
    rgba(cr, C_CARD, 1.0);
    cairo_fill(cr);
    cairo_arc(cr, 24.0, 27.0, 15.0, 0.0, 2.0 * PI);
    rgba(cr, C_ACCENT_LO, 0.9);
    cairo_set_line_width(cr, 1.2);
    cairo_stroke(cr);
}

/* Small and medium icons are drawn at exact pixel sizes, so disable
   antialiasing and use hard font bits to keep their edges well defined. */
static void icon_set_crisp(cairo_t *cr, int target)
{
    if (target > 48) return;
    cairo_set_antialias(cr, CAIRO_ANTIALIAS_NONE);
    cairo_font_options_t *fo = cairo_font_options_create();
    cairo_font_options_set_antialias(fo, CAIRO_ANTIALIAS_NONE);
    cairo_font_options_set_hint_style(fo, CAIRO_HINT_STYLE_FULL);
    cairo_font_options_set_hint_metrics(fo, CAIRO_HINT_METRICS_ON);
    cairo_set_font_options(cr, fo);
    cairo_font_options_destroy(fo);
}

/* The toolbar navigation icons use glyphs with slightly translucent accent
 * colors. Lift every covered pixel to full alpha (undoing cairo's premulti-
 * plied storage) so they read as solid against the window gradient. */
static void icon_force_opaque(cairo_surface_t *sf)
{
    if (!sf || cairo_surface_status(sf) != CAIRO_STATUS_SUCCESS) return;
    cairo_surface_flush(sf);
    unsigned char *data = cairo_image_surface_get_data(sf);
    int stride = cairo_image_surface_get_stride(sf);
    int w = cairo_image_surface_get_width(sf);
    int h = cairo_image_surface_get_height(sf);
    if (!data) return;
    for (int y = 0; y < h; y++) {
        uint32_t *row = (uint32_t *)(data + y * stride);
        for (int x = 0; x < w; x++) {
            uint32_t p = row[x];
            uint32_t a = p >> 24;
            if (a == 0 || a == 255) continue;
            uint32_t r = (p >> 16) & 0xff, g = (p >> 8) & 0xff, b = p & 0xff;
            r = (r * 255u + a / 2u) / a;
            g = (g * 255u + a / 2u) / a;
            b = (b * 255u + a / 2u) / a;
            if (r > 255) r = 255;
            if (g > 255) g = 255;
            if (b > 255) b = 255;
            row[x] = (255u << 24) | (r << 16) | (g << 8) | b;
        }
    }
    cairo_surface_mark_dirty(sf);
}

static int icon_toolbar_name(const char *n)
{
    return !strcmp(n, "go-previous-symbolic") ||
           !strcmp(n, "go-next-symbolic") ||
           !strcmp(n, "go-up-symbolic") ||
           !strcmp(n, "user-home-symbolic") ||
           !strcmp(n, "view-refresh-symbolic") ||
           !strcmp(n, "menu-symbolic");
}

/* Create the transparent 48px-grid canvas shared by both icon sets. */
static cairo_surface_t *icon_canvas_begin(const char *name, int target,
                                          cairo_t **cr_out)
{
    if (!name || !*name || target < 1) return NULL;
    cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                     target, target);
    if (cairo_surface_status(sf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(sf);
        return NULL;
    }
    cairo_t *cr = cairo_create(sf);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_scale(cr, (double)target / 48.0, (double)target / 48.0);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    icon_set_crisp(cr, target);
    *cr_out = cr;
    return sf;
}

/* Draw the glyphs shared by the small and large icon renderers.  Returns 0
 * for kinds that each renderer handles differently (folders, files). */
static int icon_draw_common(cairo_t *cr, int kind)
{
    switch (kind) {
    case ICO_TRASH:
        icon_trash_glyph(cr);
        return 1;
    case ICO_DRIVE:
        icon_drive(cr);
        return 1;
    case ICO_DISC:
        icon_disc(cr);
        return 1;
    case ICO_BACK:
    case ICO_FORWARD:
    case ICO_UP:
        icon_chevron(cr, kind);
        return 1;
    case ICO_REFRESH:
        icon_refresh(cr);
        return 1;
    case ICO_SEARCH:
        icon_search(cr);
        return 1;
    case ICO_MENU:
        icon_menu(cr);
        return 1;
    case ICO_LIST:
        icon_view(cr, 0);
        return 1;
    case ICO_GRID:
        icon_view(cr, 1);
        return 1;
    default:
        return 0;
    }
}

static cairo_surface_t *icon_load(const char *name, int target)
{
    cairo_t *cr;
    cairo_surface_t *sf = icon_canvas_begin(name, target, &cr);
    if (!sf) return NULL;

    char label[16];
    int kind = icon_kind(name);
    switch (kind) {
    case ICO_FOLDER:
    case ICO_FOLDER_LINK:
    case ICO_HOME:
    case ICO_DESKTOP:
    case ICO_DOWNLOADS:
        icon_folder_body(cr);
        if (kind == ICO_HOME) icon_home_glyph(cr);
        else if (kind == ICO_DESKTOP) icon_desktop_glyph(cr);
        else if (kind == ICO_DOWNLOADS) icon_downloads_glyph(cr);
        else if (kind == ICO_FOLDER_LINK) icon_link_badge(cr);
        break;
    case ICO_TRASH:
        icon_trash_glyph(cr);
        break;
    case ICO_IMAGE:
        icon_file_body(cr, NULL);
        rounded_rect(cr, 16.0, 23.0, 17.0, 12.0, 2.0);
        rgba(cr, C_ACCENT, 0.30);
        cairo_fill(cr);
        cairo_new_path(cr);
        cairo_move_to(cr, 17.0, 33.0);
        cairo_line_to(cr, 23.0, 27.0);
        cairo_line_to(cr, 28.0, 31.0);
        cairo_line_to(cr, 32.0, 28.0);
        cairo_line_to(cr, 33.0, 34.0);
        cairo_close_path(cr);
        rgba(cr, C_ACCENT, 0.95);
        cairo_fill(cr);
        cairo_arc(cr, 29.0, 25.0, 1.8, 0.0, 2.0 * PI);
        rgba(cr, C_FG, 0.85);
        cairo_fill(cr);
        break;
    case ICO_VIDEO:
        icon_file_body(cr, NULL);
        rounded_rect(cr, 15.0, 23.0, 19.0, 12.0, 3.0);
        icon_accent_fill(cr, 15.0, 23.0, 19.0, 12.0);
        cairo_new_path(cr);
        cairo_move_to(cr, 22.0, 26.0);
        cairo_line_to(cr, 29.0, 29.0);
        cairo_line_to(cr, 22.0, 32.0);
        cairo_close_path(cr);
        rgba(cr, C_ON_ACCENT, 0.92);
        cairo_fill(cr);
        break;
    case ICO_AUDIO:
        icon_file_body(cr, NULL);
        text_draw(cr, "♪", 18, 700, C_ACCENT, 0.95,
                  24.0, 21.0, ALIGN_CENTER, 0.0);
        break;
    default:
        if (!icon_draw_common(cr, kind)) {
            icon_file_label(name, label, sizeof label);
            icon_file_body(cr, label);
        }
        break;
    }

    cairo_destroy(cr);
    if (icon_toolbar_name(name)) icon_force_opaque(sf);
    return sf;
}

/* ------------------------------------------------------------------ */
/*  Large-view icons                                                   */
/*  Dark plates with accent glyphs. Used only by the icon/tiles views;
   list, details, sidebar, toolbar and dialogs keep the icons above.   */
/* ------------------------------------------------------------------ */

static void big_icon_plate(cairo_t *cr, double x, double y,
                           double w, double h)
{
    cairo_pattern_t *p = cairo_pattern_create_linear(x, y, x, y + h);
    cairo_pattern_add_color_stop_rgba(p, 0.0, R_(C_CARD_TOP),
                                      G_(C_CARD_TOP), B_(C_CARD_TOP), 1.0);
    cairo_pattern_add_color_stop_rgba(p, 1.0, R_(C_CARD),
                                      G_(C_CARD), B_(C_CARD), 1.0);
    rounded_rect(cr, x, y, w, h, 4.0);
    cairo_set_source(cr, p);
    cairo_fill_preserve(cr);
    cairo_pattern_destroy(p);
    rgba(cr, C_ACCENT, 0.80);
    cairo_set_line_width(cr, 1.6);
    cairo_stroke(cr);
}

static void big_icon_folder(cairo_t *cr)
{
    rounded_rect(cr, 5.0, 11.0, 19.0, 8.5, 2.5);
    rgba(cr, C_ACCENT, 0.95);
    cairo_fill(cr);
    big_icon_plate(cr, 5.0, 16.0, 38.0, 26.0);
    cairo_move_to(cr, 9.0, 19.5);
    cairo_line_to(cr, 39.0, 19.5);
    rgba(cr, C_ACCENT_HI, 0.45);
    cairo_set_line_width(cr, 1.2);
    cairo_stroke(cr);
}

/* Same open-lid transition as icon_folder_body_open(), kept on the dark
 * large-view plate so a dragged-over folder does not turn into the solid
 * accent body used by the small icons. */
static void big_icon_folder_open(cairo_t *cr, double open)
{
    if (open <= 0.0) {
        big_icon_folder(cr);
        return;
    }
    if (open > 1.0) open = 1.0;

    big_icon_plate(cr, 5.0, 16.0, 38.0, 26.0);
    rounded_rect(cr, 7.0, 18.2, 34.0, 4.8, 2.4);
    rgba(cr, C_ACCENT_LO, 0.70);
    cairo_fill(cr);

    cairo_save(cr);
    cairo_translate(cr, 5.0, 16.0);
    cairo_rotate(cr, -0.62 * open);
    rounded_rect(cr, 0.0, -5.0, 19.0, 8.5, 2.5);
    rgba(cr, C_ACCENT, 0.95);
    cairo_fill(cr);
    rounded_rect(cr, 0.4, -4.6, 18.2, 7.7, 2.2);
    rgba(cr, C_ACCENT_HI, 0.70);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);
    cairo_restore(cr);

    cairo_move_to(cr, 9.0, 21.5);
    cairo_line_to(cr, 39.0, 21.5);
    rgba(cr, C_ACCENT_HI, 0.40);
    cairo_set_line_width(cr, 1.2);
    cairo_stroke(cr);
}

static void big_icon_glyph(cairo_t *cr, int kind)
{
    rgba(cr, C_ACCENT_HI, 0.96);
    cairo_set_line_width(cr, 2.6);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    if (kind == ICO_HOME) {
        cairo_move_to(cr, 16.0, 31.0);
        cairo_line_to(cr, 24.0, 23.0);
        cairo_line_to(cr, 32.0, 31.0);
        cairo_stroke(cr);
        rounded_rect(cr, 19.0, 30.0, 10.0, 9.0, 1.5);
        cairo_fill(cr);
    } else if (kind == ICO_DESKTOP) {
        rounded_rect(cr, 16.5, 23.5, 15.0, 10.0, 2.0);
        cairo_stroke(cr);
        cairo_move_to(cr, 22.0, 38.5);
        cairo_line_to(cr, 27.0, 38.5);
        cairo_stroke(cr);
    } else if (kind == ICO_DOWNLOADS) {
        cairo_move_to(cr, 24.0, 22.5);
        cairo_line_to(cr, 24.0, 32.0);
        cairo_move_to(cr, 19.5, 27.5);
        cairo_line_to(cr, 24.0, 32.5);
        cairo_line_to(cr, 28.5, 27.5);
        cairo_stroke(cr);
        cairo_move_to(cr, 17.5, 36.5);
        cairo_line_to(cr, 30.5, 36.5);
        cairo_stroke(cr);
    } else if (kind == ICO_FOLDER_LINK) {
        icon_link_badge(cr);
    }
}

static void big_icon_file(cairo_t *cr, const char *label)
{
    icon_file_path(cr);
    cairo_pattern_t *p = cairo_pattern_create_linear(
        ICON_FILE_LEFT, ICON_FILE_TOP, ICON_FILE_LEFT, ICON_FILE_BOTTOM);
    cairo_pattern_add_color_stop_rgba(p, 0.0, R_(C_CARD_TOP),
                                      G_(C_CARD_TOP), B_(C_CARD_TOP), 1.0);
    cairo_pattern_add_color_stop_rgba(p, 1.0, R_(C_CARD),
                                      G_(C_CARD), B_(C_CARD), 1.0);
    cairo_set_source(cr, p);
    cairo_fill_preserve(cr);
    cairo_pattern_destroy(p);
    rgba(cr, C_ACCENT, 0.80);
    cairo_set_line_width(cr, 1.6);
    cairo_stroke(cr);

    icon_file_corner(cr);
    rgba(cr, C_ACCENT, 0.92);
    cairo_fill(cr);

    rounded_rect(cr, ICON_FILE_LEFT + 3.5, ICON_FILE_TOP, 3.0, ICON_FILE_H, 1.5);
    rgba(cr, C_ACCENT_HI, 0.92);
    cairo_fill(cr);

    if (label && *label)
        text_draw_outlined(cr, label, 10, 700, C_ACCENT_HI, 1.0,
                           25.0, ICON_FILE_BOTTOM - 8.0, ALIGN_CENTER, 0.8,
                           3.2);
}

static void big_icon_file_label(const char *name, char *out, size_t cap)
{
    icon_file_type_label(name, out, cap, 1);
}

static cairo_surface_t *icon_load_big(const char *name, int target)
{
    cairo_t *cr;
    cairo_surface_t *sf = icon_canvas_begin(name, target, &cr);
    if (!sf) return NULL;

    int kind = icon_kind(name);
    char label[16];
    switch (kind) {
    case ICO_FOLDER:
    case ICO_FOLDER_LINK:
    case ICO_HOME:
    case ICO_DESKTOP:
    case ICO_DOWNLOADS:
        big_icon_folder(cr);
        big_icon_glyph(cr, kind);
        break;
    default:
        if (!icon_draw_common(cr, kind)) {
            big_icon_file_label(name, label, sizeof label);
            big_icon_file(cr, label);
        }
        break;
    }

    cairo_destroy(cr);
    return sf;
}

/* ------------------------------------------------------------------ */
/*  Data model                                                         */
/* ------------------------------------------------------------------ */

typedef struct App App;
typedef struct Menu Menu;

enum { VIEW_LIST, VIEW_ICONS, VIEW_DETAILS, VIEW_TILES };
enum { SORT_NAME, SORT_DATE, SORT_TYPE, SORT_SIZE };
enum { GROUP_NONE, GROUP_TYPE, GROUP_DATE };
enum { CTX_NONE, CTX_BACKGROUND, CTX_FILE, CTX_DRIVE };

enum {
    A_NONE = 0,
    A_OPEN, A_OPEN_NEW, A_CHOOSE_DEFAULT, A_PIN, A_UNPIN,
    A_CUT, A_COPY, A_COPY_PATH, A_SHORTCUT, A_DELETE, A_DELETE_PERMANENT,
    A_RESTORE, A_RENAME, A_PROPERTIES,
    A_VIEW_LIST, A_VIEW_ICONS, A_VIEW_DETAILS, A_VIEW_TILES,
    A_SORT_NAME, A_SORT_DATE, A_SORT_TYPE, A_SORT_SIZE,
    A_SORT_ASC, A_SORT_DESC,
    A_GROUP_NONE, A_GROUP_TYPE, A_GROUP_DATE,
    A_NEW_FOLDER, A_NEW_TEXT, A_NEW_SHORTCUT, A_NEW_ZIP,
    A_REFRESH, A_PASTE, A_PASTE_INTO, A_UNDO, A_SELECT_ALL, A_HIDDEN,
    A_GO_BACK, A_GO_FORWARD, A_GO_UP, A_GO_HOME, A_MENU,
    A_DRIVE_OPEN, A_DRIVE_MOUNT, A_DRIVE_UNMOUNT, A_DRIVE_EJECT,
    A_EXTRACT_HERE, A_COMPRESS_TARGZ, A_COMPRESS_TAR, A_COMPRESS_ZIP,
    A_QUIT
};
#define A_APP_BASE 1000
#define A_APP_MAX  1300
#define MENU_MAX_ITEMS 320
#define APP_CHOICE_ROWS 9

typedef struct {
    char name[NAME_MAX + 1];
    char path[PATH_MAX];
    int is_dir, is_link;
    mode_t mode;
    off_t size;
    time_t mtime;
    long mtime_ns;
    /* mtime used for date sorting.  A folder that receives a drop keeps its
     * pre-drop value here so it does not jump to the top when its real mtime
     * changes. */
    time_t sort_mtime;
    char icon[64];
    char type[48];
    /* Folder content sizes are computed on demand, not during dir_load().
     * 0 = unknown, 1 = measured (e->size holds the recursive byte size),
     * 2 = unavailable, 3 = queued on the worker, 4 = measuring with a
     * partial e->size. */
    unsigned char count_state;
    /* First paint that asked for the folder size; a row has to stay on
     * screen briefly before a walk is queued for it. */
    double size_seen_at;
} Entry;

typedef struct {
    char path[PATH_MAX];
    time_t mtime;
    off_t size;
    int px;
    int state;              /* 0 empty, 1 queued/running, 2 ready */
    int failed;
    unsigned gen;
    cairo_surface_t *sf;
    unsigned long long used;
    unsigned long long seen;   /* paint frame that last asked for this thumb */
    unsigned retries;          /* consecutive render failures */
    unsigned long long retry_frame; /* earliest paint allowed to retry */
} ThumbEnt;

typedef struct {
    char dev[80];
    char label[128];
    char mount[PATH_MAX];
    char size[32];
    char fstype[32];
    char model[160];
    char avail[64];
    char object[160];           /* UDisks2 block object path */
    char drive_object[160];     /* UDisks2 drive object path */
    int removable, mounted, is_optical;
    double used;
    char icon[64];
} Drive;

typedef struct {
    char name[128];
    char exec[512];
    char id[160];
    char icon[64];
    char mime[2048];
} AppEnt;

typedef struct {
    int kind; /* 0 action, 1 separator, 2 submenu, 3 check */
    int id;
    char label[96];
    char shortcut[24];
    char icon[64];      /* optional Freedesktop icon name (Open With apps) */
    int enabled;
    int checked;
    Menu *sub;
} MenuItem;

typedef struct {
    struct wl_buffer *buffer;
    void *data;
    size_t size;
    int width, height;
    int busy, retired;
    void *owner;                /* owning Menu for buffers that outlive it */
} ShmBuf;

static void shm_buffer_destroy(ShmBuf *b);

struct Menu {
    App *app;
    Menu *parent;
    struct wl_surface *surface, *xdg_surface_owner;
    struct xdg_surface *xdg_surface;
    struct xdg_popup *popup;
    struct wl_callback *frame_cb;
    ShmBuf bufs[2];
    /* A retired menu stays alive until every busy wl_buffer has released. */
    Menu *retired_next;
    int pending_bufs;
    int configured, dirty, done;
    int w, h;               /* w/h are the visible popup size */
    int max_h;              /* optional per-popup visible-height cap */
    int content_h;          /* full height of all menu rows */
    int max_scroll;         /* content_h - h, in pixels */
    int scroll;             /* wheel-driven offset, in pixels */
    int hover, anchor_x, anchor_y;
    /* Popup-border lap on menu open. */
    double popup_anim_start;
    int popup_anim_active;
    int px, py;
    int n;
    MenuItem items[MENU_MAX_ITEMS];
};

typedef struct {
    int type; /* 1 rename, 2 new item, 3 properties, 4 delete, 5 default app */
    char title[128];
    char text[512];
    char path[PATH_MAX];
    char lines[12][256];
    int nlines;
    int cursor;
    int choices[A_APP_MAX - A_APP_BASE];
    int nchoices, selected, first;
    int launch_after;
} Dialog;

static int dialog_height(int type)
{
    if (type == 3) return 290;
    if (type == 5) return 420;
    return 176;
}

/* One asynchronous udisks2 operation. Callbacks run in our GMainContext and
 * only flip `done`; the Wayland loop finishes the job on the next tick. */
typedef struct {
    App *app;
    char dev[80];
    char object[160];           /* stable UDisks2 block object path */
    char drive_object[160];     /* stable UDisks2 drive object path */
    char mount[PATH_MAX];
    char result[512];
    gpointer proxy;             /* UDisksFilesystem or UDisksDrive ref */
    GCancellable *cancel;
    int op;                     /* 0 mount, 1 unmount, 2 eject */
    int active, done, code;
} Job;

/* One live copy/move/trash/delete operation and its themed progress window. */
enum { XOP_COPY = 0, XOP_MOVE = 1, XOP_TRASH = 2, XOP_DELETE = 3,
       XOP_RESTORE = 4, XOP_EXTRACT = 5, XOP_COMPRESS = 6 };

static const char *xfer_title(int op)
{
    switch (op) {
    case XOP_MOVE:     return "Moving files";
    case XOP_TRASH:    return "Moving to Trash";
    case XOP_DELETE:   return "Deleting files";
    case XOP_RESTORE:  return "Restoring files";
    case XOP_EXTRACT:  return "Extracting archive";
    case XOP_COMPRESS: return "Compressing files";
    default:           return "Copying files";
    }
}

typedef struct {
    App *app;
    pid_t pid;
    int fd;
    char buf[4096];
    size_t len;
    int active, cut, op, internal;
    int show_pending;                       /* progress window is delayed */
    double show_at;                         /* monotonic time to show it */
    long long total_items, items_done;
    long long total_bytes, bytes_done;
    int done_items, failed;
    double speed, speed_t0, speed_bytes0;
    char current[NAME_MAX + 1];
    /* Only reload the view on completion if the copy actually touched it. */
    char src_dir[PATH_MAX];
    char dst_dir[PATH_MAX];
    char result_path[PATH_MAX];

    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct zxdg_toplevel_decoration_v1 *decoration;
    struct wl_callback *frame_cb;
    ShmBuf bufs[2];
    int configured, dirty;
    int w, h;
} Transfer;

/* Dialogs are separate xdg-toplevels with server-side decorations instead of
 * overlays painted inside the main window. */
typedef struct {
    App *app;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct zxdg_toplevel_decoration_v1 *decoration;
    struct wl_callback *frame_cb;
    ShmBuf bufs[2];
    int configured, dirty, w, h;
} DialogWin;

typedef struct {
    struct wl_output *output;
    uint32_t global_name;
    int32_t scale;
    int entered;
    App *app;
} Output;

/* One context per wl_data_offer.  MIME events arrive before the enter()
 * or selection() event that says whether an offer is for DnD or clipboard,
 * so the flags have to live on the offer itself, not in a single slot. */
typedef struct DataOffer {
    App *app;
    struct wl_data_offer *offer;
    struct DataOffer *next;
    unsigned uris : 1;
    unsigned gnome : 1;
    unsigned text : 1;
    char text_mime[64];
} DataOffer;

/* Frozen selection payload.  wl_data_source.send is a callback from the
 * compositor and must never read live app state that can change later. */
typedef struct {
    char paths[64][PATH_MAX];
    int n;
    int cut;
    char text[16384];
    int has_text;
} ClipSnapshot;

/* Nonblocking wl_data_offer.receive() in progress. */
typedef struct {
    int fd;
    size_t len;
    int gnome;
    int overflow;
    int attempt;
    double deadline;
    /* Folder this paste should land in, captured when the menu item fires
     * and kept until the async offer read completes. */
    char dest[PATH_MAX];
    int has_dest;
    /* 64 paths at PATH_MAX plus the gnome verb and separators. */
    char buf[64 * PATH_MAX + 4096];
} ClipRead;

/* Nonblocking wl_data_source.send() writes, like GTK's GOutputStream writer. */
typedef struct ClipWrite {
    struct ClipWrite *next;
    int fd;
    char *buf;
    size_t len, off;
} ClipWrite;

/* What is under an active drop point. */
enum { DND_DROP_NONE, DND_DROP_FILE, DND_DROP_DIR, DND_DROP_NOOP };

#define DND_FOLDER_OPEN_MS  190
#define DND_FOLDER_CLOSE_MS 130

struct App {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm_base;
    struct zxdg_decoration_manager_v1 *deco_manager;
    struct zxdg_toplevel_decoration_v1 *decoration;
    struct xdg_toplevel_icon_manager_v1 *icon_manager;
    struct wp_cursor_shape_manager_v1 *cursor_manager;
    struct wp_cursor_shape_device_v1 *cursor_device;
    uint32_t cursor_shape, cursor_serial, cursor_applied_serial;
    struct wl_seat *seat;
    uint32_t seat_global;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    uint32_t pointer_serial;
    /* Route clicks by the surface that actually has pointer focus; a cached
     * target can go stale when a menu popup is destroyed under the pointer. */
    struct wl_surface *pointer_surface;
    int pointer_target; /* 0 none, 1 main, 2 menu, 3 dialog */
    Menu *pointer_menu;
    double pointer_x, pointer_y;

    /* Wayland drag and drop */
    struct wl_data_device_manager *data_device_manager;
    struct wl_data_device *data_device;
    struct wl_data_source *dnd_source;  /* outgoing drag */
    struct wl_surface *dnd_icon_surface; /* drag icon surface */
    ShmBuf dnd_icon_buf;                 /* its backing buffer */
    struct wl_data_offer *dnd_offer;    /* incoming drag */
    DataOffer *dnd_ctx;                 /* context for dnd_offer */
    DataOffer *offers;                  /* all live offer contexts */
    uint32_t dnd_enter_serial;
    int dnd_accept, dnd_accepted;
    int dnd_pending;                    /* left press on a file, awaiting threshold */
    int dnd_press_x, dnd_press_y;
    uint32_t dnd_press_serial;
    uint32_t dnd_action;                /* negotiated drag action (source side) */
    uint32_t dnd_offer_action;          /* action reported by wl_data_offer.action */
    int dnd_have_gnome;                 /* incoming drag offers cut/copy verb */
    int dnd_actions_set;                /* source actions advertised once per drag */
    int dnd_ctrl, dnd_shift;            /* live Windows-style drag modifiers */
    struct wl_surface *dnd_target_surface; /* surface the drag entered */
    double dnd_drop_x, dnd_drop_y;      /* last enter/motion coordinates */
    int dnd_drop_kind;                  /* current drop target, see DND_DROP_* */
    char dnd_drop_dir[PATH_MAX];        /* directory the drop would land in */
    /* Folder whose icon is opening/closing under the drag pointer. */
    char dnd_folder_path[PATH_MAX];
    double dnd_folder_t0;
    int dnd_folder_open;                /* 1 opening/open, 0 closing */
    char dnd_paths[64][PATH_MAX];       /* snapshot of our outgoing drag payload */
    int n_dnd_paths;

    /* Wayland clipboard (wl_data_device selection) */
    struct wl_data_source *clip_source;  /* we own the selection */
    struct wl_data_offer *clip_offer;    /* another client owns it */
    DataOffer *clip_ctx;                 /* context for clip_offer */
    ClipSnapshot clip_snap;              /* payload we published */
    ClipRead clip_read;                  /* async remote paste */
    ClipWrite *clip_writes;              /* pending source.send writes */
    int clip_cache_valid;                /* clipboard[] belongs to clip_ctx */
    uint32_t clip_serial;                /* last input serial for set_selection */

    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;

    int configured, dirty, quit;
    struct wl_callback *frame_cb;
    ShmBuf bufs[4];
    int scale, fixed_scale, has_argb;
    Output outputs[8];
    double WIN_W, WIN_H;
    int state_w, state_h, state_maximized;

    struct xkb_context *xkb_ctx;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;

    /* jtlabwc only advertises repeat_info; it does not send synthetic repeated
     * key events, so the client generates them from these deadlines. */
    uint32_t repeat_key;
    xkb_keysym_t repeat_sym;
    int repeat_active, repeat_ctrl, repeat_alt, repeat_shift;
    double repeat_at, repeat_delay, repeat_rate;

    char cwd[PATH_MAX];
    /* Set by --select FILE (or a file passed as PATH).  The folder is opened
     * normally and this entry is highlighted once its directory is loaded. */
    char cli_start[PATH_MAX];
    char pending_select[NAME_MAX + 1];
    int pending_select_stage;      /* 0: none, 1: applied, 2: re-applied */
    /* Basenames created by the last paste/drop.  Kept until the user selects
     * something or navigates away so automatic rescans cannot wipe the
     * highlight on freshly created entries. */
    char post_dir[PATH_MAX];
    char post_names[64][NAME_MAX + 1];
    int n_post_names, post_armed;
    /* A folder that just received a drop keeps its old date-sort key, so the
     * directory mtime bump cannot move it to the top of the current view. */
    char sort_fix_path[PATH_MAX];
    time_t sort_fix_mtime;
    int sort_fix_valid;
    /* Shared appearance.conf toggle for all accent-border laps. */
    int border_anim_enabled;
    /* Icon theme name from ~/.config/jt/appearance.conf (no GTK). */
    char icon_theme[128];
    /* >0: lap running; -1: lap already played for this batch. */
    double post_sel_anim_start;
    char *hist[64];
    int hist_n, hist_cap, hist_pos;
    Entry *ents;              /* entries currently painted */
    int n_ents, cap_ents;
    Entry *dir_ents;          /* full listing of a->cwd */
    int n_dir, cap_dir;
    Entry *search_ents;       /* current query's matches under a->cwd */
    int n_search, cap_search;
    int sort_by, sort_desc, group_by, view, show_hidden;
    int scroll, sidebar_scroll, scroll_max;
    int sb_drag;                /* scrollbar thumb is being dragged */
    int sb_hover;               /* pointer is over the scrollbar */
    double sb_grab;             /* pointer offset inside the thumb */
    int sel, anchor;
    int hover_row, hover_btn;
    int hover_side;             /* sidebar row under pointer, see SIDE_HOV_* */
    int side_hov_last;          /* previous hover_side, for dt reset */
    float side_hov[SIDE_HOV_COUNT];
    double side_hov_t;
    unsigned char *selected;
    int n_selected;

    UDisksClient *udisks;
    GMainContext *dbus_ctx;
    int drives_dirty;           /* set by UDisks2 signals */

    Drive drives[48];
    int n_drives;
    int sidebar_drive;
    char sidebar_drive_dev[80]; /* stable identity for the highlighted row */
    /* Device to open once udisks reports it mounted.  The mount call can
     * finish before the drive list refresh sees the new mount point. */
    char pending_mount_dev[80];
    int drives_y0;
    double last_click_t;
    int last_click_row;
    int drag_select, drag_add;
    double drag_x0, drag_y0, drag_x1, drag_y1;

    char clipboard[64][PATH_MAX];
    int n_clip, clip_cut;
    char last_cut[PATH_MAX];

    Menu *menu;
    Menu *retired_menus;        /* freed menus with buffers still owned by compositor */
    int ctx_kind, ctx_index;
    Dialog dialog;

    char path_edit[PATH_MAX];
    int editing_path, path_cursor;

    /* Top-right search box. dir_ents stays the current folder; search_ents
     * holds only names matching the current query (or that folder when the
     * query is empty); a->ents is the filtered list on screen. The caret uses
     * absolute deadlines so blinking does not drift. */
    char search[128];
    int search_cursor;
    int searching;             /* field has keyboard focus */
    int search_active;         /* search result view is on screen */
    int search_truncated;
    unsigned search_gen;       /* only results for this generation are applied */
    int search_pending;        /* worker scan in flight */
    int saved_view;            /* view to restore when search closes */
    int caret_on;
    double caret_next;
    double search_box_x, search_box_w; /* last drawn geometry, for hit-tests */

    char status[256];
    double status_t;

    char favorites[24][PATH_MAX];
    int n_favorites;

    AppEnt apps[A_APP_MAX - A_APP_BASE];
    int n_apps;
    Job jobs[8];
    int n_jobs;
    Transfer xfer;
    DialogWin dlg;

    struct {
        char name[64];
        int px, big;
        cairo_surface_t *sf;
        unsigned long long used;    /* last-access stamp, for LRU eviction */
    } icons[ICON_CACHE_MAX];
    int n_icons;
    unsigned long long icon_clock;

    /* Folder content sizes, filled lazily from the details column/properties. */
    struct {
        char path[PATH_MAX];
        time_t mtime;
        long mtime_ns;
        long long count;
        unsigned char state;
        unsigned long long used;
    } counts[COUNT_CACHE_MAX];
    int n_counts;
    unsigned long long count_clock;

    ThumbEnt thumbs[THUMB_CACHE_MAX];
    unsigned long long thumb_clock;
    unsigned long long thumb_frame;
    int thumb_queued_this_frame;
    /* Set when a painted row is waiting out the size-request debounce, so
     * the main loop keeps painting until the request is queued. */
    int size_probe;

    cairo_t *measure;
    cairo_surface_t *measure_surf;

    int ctl_fd, ctl_client_fd;
    char ctl_buf[256];
    size_t ctl_len;

    /* Live directory watch, like Nemo's GFileMonitor backend. */
    int ino_fd, ino_wd, ino_pending;
    double ino_at;

    volatile sig_atomic_t signal_quit;
};

/* The default-app chooser is painted on the main surface instead of a second
 * toplevel. It is usually opened from a menu popup, which still holds the
 * pointer grab while the new window is created; a fresh toplevel can miss that
 * focus handoff and silently swallow every click. Drawing it on the surface
 * that already has pointer focus makes the whole panel reliably clickable. */
static void default_dialog_origin(const App *a, double *x, double *y)
{
    double w = 460.0;
    double h = (double)dialog_height(5);
    *x = (a->WIN_W - w) / 2.0;
    *y = (a->WIN_H - h) / 2.0;
    if (*x < 0.0) *x = 0.0;
    if (*y < 0.0) *y = 0.0;
}

static App *g_app_signal;

/* Bumped on every directory change so in-flight thumbnail work from the old
 * folder is discarded instead of painting a stale frame. */
static atomic_uint g_thumb_gen;
/* Same idea for the folder-size walks, which are much longer and must stop
 * as soon as the listing they belong to is gone. */
static atomic_uint g_size_gen;

static int size_submit(const char *path, time_t mtime, long mtime_ns,
                       unsigned gen);
static void watch_update(App *a, const char *path);
static void dir_load(App *a, const char *path);
static void search_rebuild(App *a, int reset);
static void search_cancel_pending(App *a);
static void search_start(App *a);
static void search_stop(App *a);
static void search_sort(App *a);
static void search_caret_reset(App *a);
static void caret_reset(App *a);
static void caret_tick(App *a);
static void caret_draw(cairo_t *cr, const char *text, int cursor,
                       double font_size, int weight,
                       double x, double top_y, double bottom_y,
                       double max_w);
static void keyboard_cancel_repeat(App *a);
static void scroll_index_into_view(App *a, int idx);
static int  view_scroll_max(App *a);
static void post_xfer_disarm(App *a);
static void apply_post_xfer_selection(App *a);
static void apply_pending_select(App *a);
static void clipboard_publish(App *a);
static void clipboard_publish_text(App *a, const char *text);
static int  clipboard_fetch(App *a, int *cut, const char *dest_dir);
static int  clipboard_has(App *a);
static void clip_read_cancel(App *a);
static void clip_write_cancel_all(App *a);
static void clip_write_poll(App *a, int fd);
static uint32_t dnd_decide_action(App *a, const char *src, const char *dst);
static void dnd_modifiers_snapshot(App *a);
static void dnd_source_update_actions(App *a);
static void dnd_offer_update_actions(App *a);
static int  dnd_drop_target(App *a, double x, double y, char dir[PATH_MAX]);
static void dnd_target_refresh(App *a);
static int  dnd_folder_anim_active(App *a);
static void dnd_folder_anim_tick(App *a);
static void dnd_folder_anim_stop(App *a);
static void dnd_folder_anim_clear(App *a);
static double dnd_folder_open_amount(App *a, const char *path);
static void sort_freeze_dir(App *a, const char *dir);

/* ---- sidebar hover easing (driven by wl_surface.frame / vsync) ------- */

/* Fade every sidebar row toward its target on the compositor frame clock.
 * Only the row under the pointer has a target of 1, so old highlights fade
 * out while the new one fades in. Returns 1 while anything is still moving. */
static int side_hover_tick(App *a)
{
    double now = mono_sec();
    double dt = now - a->side_hov_t;
    a->side_hov_t = now;
    if (a->hover_side != a->side_hov_last) {
        a->side_hov_last = a->hover_side;
        /* Don't charge idle time to the first frame of a new hover. */
        dt = 1.0 / 60.0;
    }
    if (dt < 0.0) dt = 0.0;
    if (dt > 0.1) dt = 0.1;

    double k = 1.0 - exp(-dt / 0.055);
    int moving = 0;
    for (int i = 0; i < SIDE_HOV_COUNT; i++) {
        float target = (i == a->hover_side) ? 1.0f : 0.0f;
        float v = a->side_hov[i];
        if (fabsf((float)target - v) < 0.004f) {
            if (v != target) {
                a->side_hov[i] = target;
                moving = 1;
            }
            continue;
        }
        v += (float)((double)(target - v) * k);
        a->side_hov[i] = v;
        moving = 1;
    }
    if (moving) a->dirty = 1;
    return moving;
}

static int trash_files_dir(char *out, size_t cap);
static int quick_access_places(char places[8][PATH_MAX]);

/* Shared geometry for sidebar hit testing and drawing. Returns the hover
 * slot for a point, or -1 when the pointer is over a header/gap. */
static int side_hover_slot(App *a, double x, double y)
{
    if (x < 0.0 || x >= SIDEBAR_W ||
        y < TOOLBAR_H || y >= a->WIN_H - STATUS_H) return -1;

    int nf = a->n_favorites > 24 ? 24 : a->n_favorites;
    char places[8][PATH_MAX];
    int np = quick_access_places(places);
    double qy = TOOLBAR_H + 30.0 - (double)a->sidebar_scroll;
    double qend = qy + (double)(nf + np) * 28.0;
    if (y >= qy && y < qend)
        return (int)((y - qy) / 28.0);

    double dy = TOOLBAR_H + 64.0 + (double)(nf + np) * 28.0 -
                (double)a->sidebar_scroll;
    if (y >= dy - 3.0 && y < dy + (double)a->n_drives * 40.0 - 2.0) {
        int i = (int)((y - dy) / 40.0);
        if (i >= 0 && i < a->n_drives) return SIDE_HOV_DRIVE + i;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/*  Filesystem helpers                                                 */
/* ------------------------------------------------------------------ */

static void path_join(char *out, size_t n, const char *a, const char *b)
{
    size_t la = strlen(a);
    int slash = la > 0 && a[la - 1] == '/';
    snprintf(out, n, "%s%s%s", a, slash ? "" : "/", b);
}

static const char *base_name(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

/* Windows Explorer rules: Ctrl copies, Shift moves, otherwise a drop moves
 * within one filesystem and copies across filesystems.  With no source path
 * (an offer from another client) the filesystem test is deferred until the
 * URI list has been read, so the default here is the safe copy. */
static uint32_t dnd_decide_action(App *a, const char *src, const char *dst)
{
    if (a->dnd_ctrl && !a->dnd_shift)
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    if (a->dnd_shift && !a->dnd_ctrl)
        return WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
    if (src && *src && dst && *dst) {
        struct stat ss, ds;
        if (stat(src, &ss) == 0 && stat(dst, &ds) == 0)
            return ss.st_dev == ds.st_dev
                       ? WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE
                       : WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    }
    return WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
}

static void dnd_modifiers_snapshot(App *a)
{
    if (!a->xkb_state) {
        a->dnd_ctrl = a->dnd_shift = 0;
        return;
    }
    a->dnd_ctrl = xkb_state_mod_name_is_active(a->xkb_state, XKB_MOD_NAME_CTRL,
                                               XKB_STATE_MODS_EFFECTIVE) > 0;
    a->dnd_shift = xkb_state_mod_name_is_active(a->xkb_state, XKB_MOD_NAME_SHIFT,
                                                XKB_STATE_MODS_EFFECTIVE) > 0;
}

/* wlroots rejects a second set_actions, and rejects changes after start_drag.
 * Advertise both supported actions once; the target chooses from live state. */
static void dnd_source_update_actions(App *a)
{
    if (a->dnd_actions_set || !a->dnd_source ||
        wl_data_source_get_version(a->dnd_source) <
            WL_DATA_SOURCE_SET_ACTIONS_SINCE_VERSION)
        return;
    wl_data_source_set_actions(a->dnd_source,
        WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY |
        WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE);
    a->dnd_actions_set = 1;
}

static void dnd_offer_update_actions(App *a)
{
    if (!a->dnd_offer || !a->dnd_accepted ||
        wl_data_offer_get_version(a->dnd_offer) <
            WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION)
        return;
    uint32_t supported = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY |
                         WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
    uint32_t preferred;
    if (a->dnd_drop_kind == DND_DROP_FILE || a->dnd_drop_kind == DND_DROP_NOOP) {
        supported = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        preferred = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    } else {
        preferred = dnd_decide_action(a,
                    a->n_dnd_paths ? a->dnd_paths[0] : NULL,
                    a->dnd_drop_dir[0] ? a->dnd_drop_dir : a->cwd);
    }
    wl_data_offer_set_actions(a->dnd_offer, supported, preferred);
}

static double dnd_folder_elapsed_ms(App *a)
{
    return (mono_sec() - a->dnd_folder_t0) * 1000.0;
}

static double dnd_folder_ease_out(double p)
{
    if (p <= 0.0) return 0.0;
    if (p >= 1.0) return 1.0;
    p = 1.0 - p;
    return 1.0 - p * p * p;
}

static double dnd_folder_ease_in(double p)
{
    if (p <= 0.0) return 0.0;
    if (p >= 1.0) return 1.0;
    return p * p;
}

static int dnd_folder_anim_active(App *a)
{
    if (!a->dnd_folder_path[0]) return 0;
    double dur = a->dnd_folder_open ? DND_FOLDER_OPEN_MS
                                    : DND_FOLDER_CLOSE_MS;
    return dnd_folder_elapsed_ms(a) < dur;
}

static void dnd_folder_anim_tick(App *a)
{
    if (!a->dnd_folder_path[0]) return;
    double dur = a->dnd_folder_open ? DND_FOLDER_OPEN_MS
                                    : DND_FOLDER_CLOSE_MS;
    if (dnd_folder_elapsed_ms(a) < dur) {
        a->dirty = 1;
        return;
    }
    if (!a->dnd_folder_open) {
        a->dnd_folder_path[0] = 0;
        a->dnd_folder_t0 = 0.0;
        a->dnd_folder_open = 1;
        a->dirty = 1;
    }
}

/* Animate the folder under the drag pointer.  Repeated motion events over the
 * same icon must not restart the open animation on every frame. */
static void dnd_folder_anim_set(App *a, const char *path, int open)
{
    if (!path || !*path) {
        dnd_folder_anim_stop(a);
        return;
    }
    if (a->dnd_folder_path[0] && !strcmp(a->dnd_folder_path, path) &&
        a->dnd_folder_open == open)
        return;
    snprintf(a->dnd_folder_path, sizeof a->dnd_folder_path, "%s", path);
    a->dnd_folder_open = open;
    a->dnd_folder_t0 = mono_sec();
    a->dirty = 1;
}

static void dnd_folder_anim_stop(App *a)
{
    if (!a->dnd_folder_path[0] || !a->dnd_folder_open) return;
    a->dnd_folder_open = 0;
    a->dnd_folder_t0 = mono_sec();
    a->dirty = 1;
}

static void dnd_folder_anim_clear(App *a)
{
    if (!a->dnd_folder_path[0]) return;
    a->dnd_folder_path[0] = 0;
    a->dnd_folder_t0 = 0.0;
    a->dnd_folder_open = 1;
    a->dirty = 1;
}

static double dnd_folder_open_amount(App *a, const char *path)
{
    if (!a->dnd_folder_path[0] || !path || strcmp(a->dnd_folder_path, path))
        return 0.0;
    double ms = dnd_folder_elapsed_ms(a);
    if (a->dnd_folder_open) {
        if (ms <= 0.0) return 0.0;
        if (ms >= DND_FOLDER_OPEN_MS) return 1.0;
        return dnd_folder_ease_out(ms / DND_FOLDER_OPEN_MS);
    }
    if (ms <= 0.0) return 1.0;
    if (ms >= DND_FOLDER_CLOSE_MS) return 0.0;
    return 1.0 - dnd_folder_ease_in(ms / DND_FOLDER_CLOSE_MS);
}

static void dnd_target_refresh(App *a)
{
    char dir[PATH_MAX] = { 0 };
    int kind = DND_DROP_NONE;
    if (a->dnd_target_surface == a->surface)
        kind = dnd_drop_target(a, a->dnd_drop_x, a->dnd_drop_y, dir);
    dnd_folder_anim_set(a, kind == DND_DROP_DIR ? dir : NULL, 1);
    if (!dir[0]) snprintf(dir, sizeof dir, "%s", a->cwd);
    a->dnd_drop_kind = kind;
    snprintf(a->dnd_drop_dir, sizeof a->dnd_drop_dir, "%s", dir);
    dnd_offer_update_actions(a);
    dnd_source_update_actions(a);
}

/* Hold a folder's old date-sort key through the reloads caused by a drop. */
static void sort_freeze_dir(App *a, const char *dir)
{
    if (!dir || !*dir) return;
    for (int i = 0; i < a->n_ents; i++) {
        if (strcmp(a->ents[i].path, dir)) continue;
        snprintf(a->sort_fix_path, sizeof a->sort_fix_path, "%s", dir);
        a->sort_fix_mtime = a->ents[i].mtime;
        a->sort_fix_valid = 1;
        return;
    }
}

static void sort_stable_apply(App *a, Entry *e)
{
    if (!a->sort_fix_valid || !e) return;
    if (!strcmp(e->path, a->sort_fix_path))
        e->sort_mtime = a->sort_fix_mtime;
}

/* Track the exact destination names chosen for a paste/drop.  do_paste() is
 * the single funnel for both clipboard paste and external DnD, and it is the
 * only place where collision-resolved names like "file (copy)" exist. */
static void post_xfer_disarm(App *a)
{
    a->post_armed = 0;
    a->n_post_names = 0;
    a->post_dir[0] = 0;
    a->post_sel_anim_start = 0;
}

static void post_xfer_arm(App *a, const char *dir,
                          char (*dsts)[PATH_MAX], int n)
{
    post_xfer_disarm(a);
    if (!dir || !*dir || n <= 0) return;
    snprintf(a->post_dir, sizeof a->post_dir, "%s", dir);
    for (int i = 0; i < n && a->n_post_names < 64; i++) {
        const char *name = base_name(dsts[i]);
        if (!name || !*name) continue;
        snprintf(a->post_names[a->n_post_names], NAME_MAX + 1, "%s", name);
        a->n_post_names++;
    }
    if (a->n_post_names) a->post_armed = 1;
    a->post_sel_anim_start = 0; /* starts when the entries actually appear */
}

/* Called at the end of every dir_load(), including the inotify-driven ones
 * that happen right after a transfer.  Matching is by visible name so only
 * entries that really exist get highlighted, and partial failures are safe. */
static void apply_post_xfer_selection(App *a)
{
    if (!a->post_armed || !a->post_dir[0]) return;
    if (strcmp(a->cwd, a->post_dir)) return;
    int first = -1, any = 0;
    for (int k = 0; k < a->n_post_names; k++) {
        for (int i = 0; i < a->n_ents; i++) {
            if (strcmp(a->ents[i].name, a->post_names[k])) continue;
            if (!a->selected[i]) { a->selected[i] = 1; a->n_selected++; }
            if (first < 0) first = i;
            any = 1;
        }
    }
    if (any) {
        if (first >= 0) {
            a->sel = a->anchor = first;
            scroll_index_into_view(a, first);
        }
        if (a->border_anim_enabled && a->post_sel_anim_start == 0.0)
            a->post_sel_anim_start = mono_sec();
        a->dirty = 1;
    }
}

static int post_sel_entry_pending(const App *a, int idx)
{
    if (!a || !a->border_anim_enabled || !a->post_armed || !a->selected ||
        idx < 0 || idx >= a->n_ents)
        return 0;
    if (a->post_sel_anim_start <= 0.0) return 0;
    for (int k = 0; k < a->n_post_names; k++)
        if (!strcmp(a->ents[idx].name, a->post_names[k])) return 1;
    return 0;
}

static double lap_elapsed_ms(double start)
{
    if (start <= 0.0) return SEL_LAP_MS;
    return (mono_sec() - start) * 1000.0;
}

static double post_sel_elapsed_ms(const App *a)
{
    return a ? lap_elapsed_ms(a->post_sel_anim_start) : SEL_LAP_MS;
}

static int post_sel_anim_active(const App *a)
{
    return a && a->border_anim_enabled &&
           post_sel_elapsed_ms(a) < SEL_LAP_MS;
}

/* Mark a repaint each tick and retire the batch once the lap completes. */
static int post_sel_anim_tick(App *a)
{
    if (!a || !a->border_anim_enabled || a->post_sel_anim_start <= 0.0)
        return 0;
    if (post_sel_elapsed_ms(a) > SEL_LAP_MS)
        a->post_sel_anim_start = -1;
    a->dirty = 1;
    return 1;
}

/* Turn a file path into "open its parent, highlight this name".  Keep the
 * lexical basename (not realpath's) so a symlink is selected by the name it
 * actually has in the directory listing. */
static int select_set_target(App *a, const char *target)
{
    char buf[PATH_MAX];
    snprintf(buf, sizeof buf, "%s", target ? target : "");
    size_t n = strlen(buf);
    while (n > 1 && buf[n - 1] == '/') buf[--n] = '\0';
    if (!n || !strcmp(buf, "/") || !*base_name(buf)) {
        fprintf(stderr, "jtfiles: invalid --select path '%s'\n", target);
        return 0;
    }

    const char *base = base_name(buf);
    const char *slash = strrchr(buf, '/');
    char parent[PATH_MAX];
    if (!slash)
        snprintf(parent, sizeof parent, ".");
    else if (slash == buf)
        snprintf(parent, sizeof parent, "/");
    else
        snprintf(parent, sizeof parent, "%.*s", (int)(slash - buf), buf);

    char real[PATH_MAX];
    if (!realpath(parent, real)) snprintf(real, sizeof real, "%s", parent);
    snprintf(a->cli_start, sizeof a->cli_start, "%s", real);
    snprintf(a->pending_select, sizeof a->pending_select, "%s", base);
    return 1;
}

/* Strip --select FILE / --select=FILE and remember what to highlight.
 * A plain file path argument is treated the same way.  If a directory is
 * given as PATH, a relative --select name is resolved inside that directory. */
static int select_cli(int *argc, char **argv, App *a)
{
    const char *target = NULL;
    int from_flag = 0;

    for (int i = 1; i < *argc;) {
        if (!strcmp(argv[i], "--select")) {
            if (i + 1 >= *argc || !*argv[i + 1]) {
                fprintf(stderr, "%s: --select requires a file path\n", argv[0]);
                return 0;
            }
            target = argv[i + 1];
            from_flag = 1;
            for (int j = i; j + 2 <= *argc; j++) argv[j] = argv[j + 2];
            *argc -= 2;
        } else if (!strncmp(argv[i], "--select=", 9)) {
            if (!argv[i][9]) {
                fprintf(stderr, "%s: --select requires a file path\n", argv[0]);
                return 0;
            }
            target = argv[i] + 9;
            from_flag = 1;
            for (int j = i; j + 1 < *argc; j++) argv[j] = argv[j + 1];
            (*argc)--;
        } else {
            i++;
        }
    }

    const char *pos = *argc > 1 ? argv[1] : NULL;
    struct stat st;
    if (!target && pos && stat(pos, &st) == 0 && !S_ISDIR(st.st_mode)) {
        target = pos;
        from_flag = 0;
    }
    if (!target) return 1;

    char full[PATH_MAX];
    if (from_flag && pos && target[0] != '/' &&
        stat(pos, &st) == 0 && S_ISDIR(st.st_mode))
        path_join(full, sizeof full, pos, target);
    else
        snprintf(full, sizeof full, "%s", target);
    return select_set_target(a, full);
}

static void fmt_size(char *out, size_t n, off_t bytes)
{
    static const char *units[] = { "B", "KB", "MB", "GB", "TB", "PB" };
    double v = (double)bytes;
    int i = 0;
    while (v >= 1024.0 && i < 5) { v /= 1024.0; i++; }
    if (i == 0) snprintf(out, n, "%lld B", (long long)bytes);
    else if (v < 10.0) snprintf(out, n, "%.1f %s", v, units[i]);
    else snprintf(out, n, "%.0f %s", v, units[i]);
}

static void fmt_date(char *out, size_t n, time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, n, "%Y/%m/%d  %H:%M", &tm);
}

static const char *ext_icon(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name) return NULL;
    const char *e = dot + 1;
    struct { const char *ext, *icon; } map[] = {
        { "txt", "text-x-generic" }, { "md", "text-x-generic" },
        { "log", "text-x-generic" }, { "rst", "text-x-generic" },
        { "pdf", "application-pdf" }, { "ps", "application-pdf" },
        { "png", "image-x-generic" }, { "jpg", "image-x-generic" },
        { "jpeg", "image-x-generic" }, { "gif", "image-x-generic" },
        { "webp", "image-x-generic" }, { "bmp", "image-x-generic" },
        { "svg", "image-x-generic" }, { "ico", "image-x-generic" },
        { "mp4", "video-x-generic" }, { "mkv", "video-x-generic" },
        { "avi", "video-x-generic" }, { "webm", "video-x-generic" },
        { "mov", "video-x-generic" }, { "mp3", "audio-x-generic" },
        { "flac", "audio-x-generic" }, { "wav", "audio-x-generic" },
        { "ogg", "audio-x-generic" }, { "opus", "audio-x-generic" },
        { "zip", "application-x-archive" }, { "tar", "application-x-archive" },
        { "gz", "application-x-archive" }, { "xz", "application-x-archive" },
        { "7z", "application-x-archive" }, { "rar", "application-x-archive" },
        { "deb", "package-x-generic" }, { "rpm", "package-x-generic" },
        { "AppImage", "application-x-executable" },
        { "iso", "application-x-cd-image" }, { "desktop", "application-x-desktop" },
        { "sh", "text-x-script" }, { "py", "text-x-script" },
        { "js", "text-x-script" }, { "c", "text-x-csrc" },
        { "h", "text-x-chdr" }, { "cpp", "text-x-c++src" },
        { "json", "text-x-generic" }, { "html", "text-html" },
        { "css", "text-x-generic" }, { "conf", "text-x-generic" },
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (!strcasecmp(e, map[i].ext)) return map[i].icon;
    return NULL;
}

/* Build the built-in quick-access rows identically for drawing, click hit
 * testing, hover slots and scroll clamping. Trash is always the last row. */
static int quick_access_places(char places[8][PATH_MAX])
{
    int np = 0;
    const char *home = getenv("HOME");
    if (home && *home) {
        snprintf(places[np++], PATH_MAX, "%s", home);
        const char *subs[] = { "Desktop", "Documents", "Downloads",
                               "Pictures", "Music", "Videos" };
        for (unsigned i = 0; i < sizeof subs / sizeof subs[0]; i++)
            path_join(places[np++], PATH_MAX, home, subs[i]);
        char trash[PATH_MAX];
        if (trash_files_dir(trash, sizeof trash) == 0)
            snprintf(places[np++], PATH_MAX, "%s", trash);
    }
    return np;
}

static int path_is_trash(const char *path)
{
    char trash[PATH_MAX];
    return trash_files_dir(trash, sizeof trash) == 0 &&
           !strcmp(path, trash);
}

static const char *place_icon(const char *path)
{
    if (path_is_trash(path)) return "user-trash";
    const char *home = getenv("HOME");
    if (home) {
        char tmp[PATH_MAX];
        if (!strcmp(path, home)) return "user-home";
        path_join(tmp, sizeof tmp, home, "Desktop");
        if (!strcmp(path, tmp)) return "user-desktop";
        path_join(tmp, sizeof tmp, home, "Documents");
        if (!strcmp(path, tmp)) return "folder-documents";
        path_join(tmp, sizeof tmp, home, "Downloads");
        if (!strcmp(path, tmp)) return "download";
        path_join(tmp, sizeof tmp, home, "Pictures");
        if (!strcmp(path, tmp)) return "folder-images";
        path_join(tmp, sizeof tmp, home, "Music");
        if (!strcmp(path, tmp)) return "folder-sound";
        path_join(tmp, sizeof tmp, home, "Videos");
        if (!strcmp(path, tmp)) return "folder-video";
    }
    if (!strcmp(path, "/")) return "drive-harddisk-root";
    return "folder";
}

static void entry_icon(Entry *e)
{
    if (e->is_dir) snprintf(e->icon, sizeof e->icon, "%s", place_icon(e->path));
    else if (e->is_link) snprintf(e->icon, sizeof e->icon, "%s", "folder-symlink");
    else {
        /* Known file types win over the executable bit, matching jtwpi: a
         * PDF that happens to be mode 755 still gets a PDF preview. */
        const char *icon = ext_icon(e->name);
        if (!icon)
            icon = S_ISREG(e->mode) &&
                   (e->mode & (S_IXUSR | S_IXGRP | S_IXOTH))
                       ? "application-x-executable" : "text-x-generic";
        snprintf(e->icon, sizeof e->icon, "%s", icon);

        /* For .desktop files, prefer the icon named inside the file. */
        size_t nlen = strlen(e->name);
        if (nlen > 8 && !strcasecmp(e->name + nlen - 8, ".desktop")) {
            FILE *f = fopen(e->path, "r");
            if (f) {
                char line[1024];
                int in_entry = 0;
                while (fgets(line, sizeof line, f)) {
                    char *s = line;
                    while (*s == ' ' || *s == '\t') s++;
                    char *end = s + strlen(s);
                    while (end > s && (end[-1] == '\n' || end[-1] == '\r' ||
                                       end[-1] == ' ' || end[-1] == '\t'))
                        *--end = '\0';
                    if (*s == '[') { in_entry = !strncmp(s, "[Desktop Entry]", 15); continue; }
                    if (!in_entry || strncmp(s, "Icon=", 5) != 0) continue;
                    const char *v = s + 5;
                    while (*v == ' ' || *v == '\t') v++;
                    if (*v) snprintf(e->icon, sizeof e->icon, "%s", v);
                    break;
                }
                fclose(f);
            }
        }
    }
}

static void entry_type(Entry *e)
{
    if (e->is_dir) snprintf(e->type, sizeof e->type, "File folder");
    else if (e->is_link) snprintf(e->type, sizeof e->type, "Shortcut");
    else {
        const char *dot = strrchr(e->name, '.');
        if (dot && dot != e->name && strlen(dot + 1) <= 12) {
            char ext[32];
            snprintf(ext, sizeof ext, "%s", dot + 1);
            for (char *p = ext; *p; p++) *p = toupper((unsigned char)*p);
            snprintf(e->type, sizeof e->type, "%s File", ext);
        } else snprintf(e->type, sizeof e->type, "File");
    }
}

/* Sorting is pure over these fields; the search worker uses a private copy
 * so it never reads the App while the UI thread is editing it. */
typedef struct {
    int sort_by, sort_desc, group_by;
} SortCtx;

static int entry_cmp_fields(const void *va, const void *vb, const SortCtx *c)
{
    const Entry *a = va, *b = vb;
    int desc = c->sort_desc;
    int r = 0;
    if (a->is_dir != b->is_dir) return a->is_dir ? -1 : 1;
    if (c->group_by == GROUP_TYPE && !a->is_dir && !b->is_dir) {
        const char *ia = strstr(a->icon, "image") ? "image" :
                          strstr(a->icon, "video") ? "video" :
                          strstr(a->icon, "audio") ? "audio" : "file";
        const char *ib = strstr(b->icon, "image") ? "image" :
                          strstr(b->icon, "video") ? "video" :
                          strstr(b->icon, "audio") ? "audio" : "file";
        int g = strcmp(ia, ib);
        if (g) return g;
    }
    if (c->group_by == GROUP_DATE) {
        int da = (int)(a->sort_mtime / 86400), db = (int)(b->sort_mtime / 86400);
        if (da != db) return desc ? db - da : da - db;
    }
    switch (c->sort_by) {
    case SORT_DATE:
        r = (a->sort_mtime > b->sort_mtime) - (a->sort_mtime < b->sort_mtime);
        break;
    case SORT_TYPE:
        r = strcmp(a->type, b->type);
        if (!r) r = strcasecmp(a->name, b->name);
        break;
    case SORT_SIZE: r = (a->size > b->size) - (a->size < b->size); break;
    default:        r = strcasecmp(a->name, b->name); break;
    }
    return desc ? -r : r;
}

static int entry_cmp(const void *va, const void *vb)
{
    App *app = g_app_signal;
    SortCtx c = { app ? app->sort_by : SORT_NAME,
                  app ? app->sort_desc : 0,
                  app ? app->group_by : GROUP_NONE };
    return entry_cmp_fields(va, vb, &c);
}

static void status_set(App *a, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(a->status, sizeof a->status, fmt, ap);
    va_end(ap);
    a->status_t = mono_sec();
    a->dirty = 1;
}

/* Folder sizes used to be computed for every subfolder inside dir_load(),
 * which turned a single navigation into hundreds of readdir() calls. Now a
 * size is only produced when the details column (or Properties) asks for it,
 * and is cached by path+mtime so back/forward navigation stays cheap. */
static void count_cache_lookup(App *a, Entry *e)
{
    for (int i = 0; i < a->n_counts; i++)
        if (a->counts[i].state && a->counts[i].mtime == e->mtime &&
            a->counts[i].mtime_ns == e->mtime_ns &&
            !strcmp(a->counts[i].path, e->path)) {
            e->size = a->counts[i].count;
            e->count_state = a->counts[i].state;
            a->counts[i].used = ++a->count_clock;
            return;
        }
}

static void count_cache_store(App *a, const Entry *e)
{
    /* Partial totals are useful on screen but must never be cached: the
     * next lookup has to keep asking until the walk is complete. */
    if (e->count_state != 1 && e->count_state != 2) return;
    int slot;
    if (a->n_counts < COUNT_CACHE_MAX) {
        slot = a->n_counts++;
    } else {
        slot = 0;
        for (int i = 1; i < COUNT_CACHE_MAX; i++)
            if (a->counts[i].used < a->counts[slot].used) slot = i;
    }
    snprintf(a->counts[slot].path, sizeof a->counts[slot].path, "%s", e->path);
    a->counts[slot].mtime = e->mtime;
    a->counts[slot].mtime_ns = e->mtime_ns;
    a->counts[slot].count = e->size;
    a->counts[slot].state = e->count_state;
    a->counts[slot].used = ++a->count_clock;
}

static void entry_count(App *a, Entry *e)
{
    if (!e->is_dir || e->count_state) return;
    count_cache_lookup(a, e);
    if (e->count_state) return;
    /* Debounce: a row only queues a walk after it stayed on screen for a
     * moment, so flicking through a folder does not start dozens of walks.
     * size_probe keeps the main loop painting until the delay expires. */
    double now = mono_sec();
    if (e->size_seen_at == 0.0 || now - e->size_seen_at < SIZE_DEBOUNCE_SEC) {
        if (e->size_seen_at == 0.0) e->size_seen_at = now;
        a->size_probe = 1;
        return;
    }
    unsigned gen = atomic_load_explicit(&g_size_gen, memory_order_relaxed);
    e->count_state = 3;
    if (!size_submit(e->path, e->mtime, e->mtime_ns, gen)) {
        e->count_state = 0;
        a->size_probe = 1;
    }
}

static void entry_size_text(App *a, Entry *e, char *out, size_t n)
{
    if (e->is_dir) {
        entry_count(a, e);
        if (e->count_state == 1) {
            fmt_size(out, n, e->size);
        } else if (e->count_state == 4) {
            char sz[32];
            fmt_size(sz, sizeof sz, e->size);
            snprintf(out, n, "~%s", sz);
        } else {
            snprintf(out, n, e->count_state == 2 ? "?" : "...");
        }
        return;
    }
    fmt_size(out, n, e->size);
}

/* Nemo refreshes a folder as soon as the kernel reports a change instead of
 * waiting for F5. Watch the current directory and coalesce bursts of events
 * into one debounced reload. */
#define WATCH_MASK (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | \
                    IN_CLOSE_WRITE | IN_ATTRIB | IN_DELETE_SELF | \
                    IN_MOVE_SELF | IN_ONLYDIR)

static void watch_update(App *a, const char *path)
{
    if (a->ino_fd < 0) return;
    if (a->ino_wd >= 0) {
        (void)inotify_rm_watch(a->ino_fd, a->ino_wd);
        a->ino_wd = -1;
    }
    if (path && *path)
        a->ino_wd = inotify_add_watch(a->ino_fd, path, WATCH_MASK);
}

static void watch_init(App *a)
{
    a->ino_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    a->ino_wd = -1;
    a->ino_pending = 0;
    a->ino_at = 0.0;
}

static void watch_drain(App *a)
{
    char buf[8192] __attribute__((aligned(__alignof__(struct inotify_event))));
    for (;;) {
        ssize_t n = read(a->ino_fd, buf, sizeof buf);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        for (char *p = buf; p < buf + n; ) {
            struct inotify_event *ev = (struct inotify_event *)p;
            if (ev->mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_IGNORED))
                a->ino_wd = -1;
            /* IN_IGNORED is emitted by watch_update() itself; don't reload
             * just because we replaced the watch after a navigation. */
            if (ev->mask & (IN_Q_OVERFLOW | IN_DELETE_SELF | IN_MOVE_SELF) ||
                !(ev->mask & IN_IGNORED))
                a->ino_pending = 1;
            p += sizeof(struct inotify_event) + ev->len;
        }
        if (a->ino_pending) a->ino_at = mono_sec() + 0.06;
    }
}

static void watch_tick(App *a)
{
    if (!a->ino_pending || mono_sec() < a->ino_at) return;
    a->ino_pending = 0;
    if (a->ino_wd < 0) watch_update(a, a->cwd);
    dir_load(a, a->cwd);
}

static void dir_load(App *a, const char *path)
{
    char real[PATH_MAX];
    if (!realpath(path, real)) snprintf(real, sizeof real, "%s", path);
    DIR *d = opendir(real);
    if (!d) {
        status_set(a, "Cannot open %s: %s", real, strerror(errno));
        return;
    }
    /* A rescan of the folder we are already viewing (delete, trash, inotify,
     * F5, ...) must not yank the user back to the top.  Navigating to a
     * different folder still starts at the first row. */
    int same_dir = !strcmp(a->cwd, real);
    int keep_scroll = same_dir && a->n_ents > 0;
    int saved_scroll = a->scroll;
    /* Reloads of the folder we are viewing (including the rescan after a
     * drop) keep the frozen sort key.  Navigating elsewhere drops it, so a
     * later visit sorts by the folder's current mtime. */
    if (!same_dir) a->sort_fix_valid = 0;
    snprintf(a->cwd, sizeof a->cwd, "%s", real);
    watch_update(a, real);
    /* Any thumbnail rendering still in flight belongs to the old folder. */
    atomic_fetch_add_explicit(&g_thumb_gen, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_size_gen, 1, memory_order_relaxed);
    for (int i = 0; i < THUMB_CACHE_MAX; i++)
        if (a->thumbs[i].state == 1) a->thumbs[i].state = 0;
    a->n_ents = 0;
    int cap = 256;
    Entry *ents = malloc((size_t)cap * sizeof *ents);
    if (!ents) { closedir(d); return; }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (!a->show_hidden && de->d_name[0] == '.') continue;
        if (a->n_ents >= cap) {
            cap *= 2;
            Entry *n = realloc(ents, (size_t)cap * sizeof *ents);
            if (!n) break;
            ents = n;
        }
        Entry *e = &ents[a->n_ents];
        memset(e, 0, sizeof *e);
        snprintf(e->name, sizeof e->name, "%s", de->d_name);
        path_join(e->path, sizeof e->path, real, de->d_name);
        struct stat st;
        if (lstat(e->path, &st) == 0) {
            e->mode = st.st_mode;
            e->size = st.st_size;
            e->mtime = st.st_mtime;
            e->mtime_ns = st.st_mtim.tv_nsec;
            e->sort_mtime = st.st_mtime;
            e->is_link = S_ISLNK(st.st_mode);
            e->is_dir = S_ISDIR(st.st_mode);
            if (e->is_link) {
                struct stat ts;
                if (stat(e->path, &ts) == 0 && S_ISDIR(ts.st_mode))
                    e->is_dir = 1;
            }
            if (e->is_dir) count_cache_lookup(a, e);
        }
        sort_stable_apply(a, e);
        entry_icon(e);
        entry_type(e);
        a->n_ents++;
    }
    closedir(d);
    /* Sorting by size compares e->size, which for folders is the recursive
     * content size. In the details view the painted rows request those sizes
     * themselves, so only non-details views need them queued up front, and a
     * handful is enough to keep the order close to the final one. */
    if (a->sort_by == SORT_SIZE && a->view != VIEW_DETAILS) {
        int queued = 0;
        unsigned gen = atomic_load_explicit(&g_size_gen, memory_order_relaxed);
        for (int i = 0; i < a->n_ents && queued < SIZE_SORT_PREQUEUE; i++) {
            Entry *e = &ents[i];
            if (!e->is_dir || e->count_state) continue;
            e->count_state = 3;
            if (size_submit(e->path, e->mtime, e->mtime_ns, gen)) queued++;
            else e->count_state = 0;
        }
    }
    qsort(ents, (size_t)a->n_ents, sizeof *ents, entry_cmp);
    free(a->dir_ents);
    a->dir_ents = ents;
    a->n_dir = a->n_ents;
    a->cap_dir = cap;

    /* Navigation always leaves search mode. Restore the saved view only when
     * leaving search; ordinary navigation must keep the view the user chose. */
    int was_search = a->search_active || a->searching;
    search_cancel_pending(a);
    free(a->search_ents);
    a->search_ents = NULL;
    a->n_search = a->cap_search = 0;
    a->searching = 0;
    a->search_active = 0;
    a->search[0] = '\0';
    a->search_cursor = 0;
    a->search_truncated = 0;
    if (was_search) a->view = a->saved_view;

    search_rebuild(a, 1);
    if (keep_scroll) {
        /* search_rebuild() resets the scroll for navigation.  Put the saved
         * position back before post-transfer selection gets a chance to move
         * it, so a paste still scrolls its new entries into view. */
        int max = view_scroll_max(a);
        a->scroll = saved_scroll;
        if (a->scroll < 0) a->scroll = 0;
        if (a->scroll > max) a->scroll = max;
    }
    apply_post_xfer_selection(a);
    a->dirty = 1;
}

static void hist_push(App *a, const char *path)
{
    if (a->hist_pos >= 0 && a->hist_pos < a->hist_n &&
        a->hist[a->hist_pos] && !strcmp(a->hist[a->hist_pos], path)) return;

    /* hist_pos starts at 0 on a zeroed App, before any entry exists. Clamp
     * the truncation point to the real history length so the first navigate
     * does not leave a NULL slot at index 0. */
    int keep = a->hist_pos + 1;
    if (keep < 0) keep = 0;
    if (keep > a->hist_n) keep = a->hist_n;
    for (int i = keep; i < a->hist_n; i++) free(a->hist[i]);
    a->hist_n = keep;
    if (a->hist_n >= 64) {
        free(a->hist[0]);
        for (int i = 1; i < a->hist_n; i++) a->hist[i - 1] = a->hist[i];
        a->hist_n--;
    }
    a->hist[a->hist_n++] = strdup(path);
    a->hist_pos = a->hist_n - 1;
}

static void navigate(App *a, const char *path, int push)
{
    post_xfer_disarm(a);
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        status_set(a, "Not a folder: %s", path);
        return;
    }
    if (push) hist_push(a, path);
    dir_load(a, path);
    snprintf(a->path_edit, sizeof a->path_edit, "%s", a->cwd);
    a->editing_path = 0;
}

static void go_hist(App *a, int dir)
{
    post_xfer_disarm(a);
    int p = a->hist_pos + dir;
    if (p < 0 || p >= a->hist_n || !a->hist[p]) return;
    a->hist_pos = p;
    dir_load(a, a->hist[p]);
    snprintf(a->path_edit, sizeof a->path_edit, "%s", a->cwd);
}

/* ---- recursive search ------------------------------------------------ *
 * The recursive walk runs on its own thread. Each query gets a generation;
 * superseding it (typing, cancelling, navigating, quitting) flips an atomic
 * flag so the worker stops mid-scan, closes its open directories and drops
 * partial results. Only a completed result for the current generation is
 * installed into a->ents on the UI thread. An empty query just lists cwd.
 * ----------------------------------------------------------------------- */

static int caret_field_active(const App *a)
{
    if (a->searching) return 1;
    if (a->editing_path) return 1;
    if (a->dialog.type == 1 || a->dialog.type == 2 || a->dialog.type == 6) return 1;
    return 0;
}

static void caret_reset(App *a)
{
    a->caret_on = 1;
    a->caret_next = mono_sec() + CARET_HALF_S;
}

static void caret_tick(App *a)
{
    if (!caret_field_active(a)) return;
    double now = mono_sec();
    if (now < a->caret_next) return;
    int flips = 0;
    while (now >= a->caret_next && flips < 8) {
        a->caret_on = !a->caret_on;
        a->caret_next += CARET_HALF_S;
        flips++;
    }
    if (flips == 8) a->caret_next = now + CARET_HALF_S;
    a->dirty = 1;
    if (a->dialog.type == 1 || a->dialog.type == 2 || a->dialog.type == 6) a->dlg.dirty = 1;
}

static void caret_draw(cairo_t *cr, const char *text, int cursor,
                       double font_size, int weight,
                       double x, double top_y, double bottom_y,
                       double max_w)
{
    char prefix[PATH_MAX];
    size_t len = strlen(text);
    if (cursor < 0) cursor = 0;
    if (cursor > (int)len) cursor = (int)len;
    snprintf(prefix, sizeof prefix, "%.*s", cursor, text);
    double cw = text_width(cr, prefix, font_size, weight, 0.0);
    if (max_w > 0.0 && cw > max_w) cw = max_w;
    rgba(cr, C_ACCENT, 0.95);
    cairo_set_line_width(cr, 1.5);
    cairo_move_to(cr, x + cw, top_y);
    cairo_line_to(cr, x + cw, bottom_y);
    cairo_stroke(cr);
}

/* Backward-compatible names used in a few places. */
static void search_caret_reset(App *a) { caret_reset(a); }

typedef struct SearchReq {
    struct SearchReq *next;
    unsigned gen;
    char cwd[PATH_MAX];
    char query[128];
    int show_hidden;
    SortCtx sort;
} SearchReq;

typedef struct SearchRes {
    struct SearchRes *next;
    unsigned gen;
    Entry *ents;
    int n, cap;
    int truncated;
} SearchRes;

typedef struct {
    unsigned gen;
    char cwd[PATH_MAX];
    char query[128];
    int show_hidden;
    Entry *ents;
    int n, cap;
    int truncated;
    int sorted;
} SearchScan;

static pthread_mutex_t search_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t search_cv = PTHREAD_COND_INITIALIZER;
static SearchReq *search_req_head, *search_req_tail;
static SearchRes *search_res_head, *search_res_tail;
static pthread_t search_tid;
static int search_thread_started, search_wake[2] = { -1, -1 };
static atomic_uint search_gen_counter = 0;
static atomic_uint search_live_gen = 0;
static atomic_uint search_done_gen = 0;
static atomic_int search_shutdown = 0;
static _Thread_local SortCtx search_sort_ctx;

/* The worker only touches its own scan, never the App, so cancellation can
 * be checked without taking a lock on every directory entry. */
static int sr_cancelled(const SearchScan *s)
{
    return atomic_load(&search_shutdown) ||
           atomic_load(&search_live_gen) != s->gen;
}

static Entry *sr_push(SearchScan *s)
{
    if (s->n >= SEARCH_MAX_RESULTS) {
        s->truncated = 1;
        return NULL;
    }
    if (s->n >= s->cap) {
        int cap = s->cap > 0 ? s->cap * 2 : 256;
        Entry *n = realloc(s->ents, (size_t)cap * sizeof *n);
        if (!n) {
            s->truncated = 1;
            return NULL;
        }
        s->ents = n;
        s->cap = cap;
    }
    Entry *e = &s->ents[s->n++];
    memset(e, 0, sizeof *e);
    return e;
}

static void sr_free(SearchScan *s)
{
    free(s->ents);
    s->ents = NULL;
    s->n = s->cap = 0;
}

static int sr_name_match(const char *name, const char *q)
{
    if (!q || !*q) return 1;
    const unsigned char *needle = (const unsigned char *)q;
    const unsigned char *hay = (const unsigned char *)name;
    for (; *hay; hay++) {
        const unsigned char *p = needle, *h = hay;
        while (*p && *h && tolower(*p) == tolower(*h)) { p++; h++; }
        if (!*p) return 1;
    }
    return 0;
}

static int search_match(const Entry *e, const char *q)
{
    return sr_name_match(e->name, q);
}

/* Kernel pseudo-filesystems under / are huge and never hold user files. */
static int sr_skip_root_dir(const char *dir, const char *name)
{
    if (strcmp(dir, "/")) return 0;
    return !strcmp(name, "proc") || !strcmp(name, "sys") ||
           !strcmp(name, "dev") || !strcmp(name, "run");
}

/* Checked before every recurse and every entry so a superseded scan stops
 * quickly and every opened DIR is still closed. */
static void sr_walk(SearchScan *s, const char *dir, int depth, int *visited)
{
    if (sr_cancelled(s) || s->truncated || depth > SEARCH_MAX_DEPTH) return;
    if (++(*visited) > SEARCH_MAX_VISITED) {
        s->truncated = 1;
        return;
    }
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (sr_cancelled(s) || s->truncated) break;
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (!s->show_hidden && de->d_name[0] == '.') continue;
        if (sr_skip_root_dir(dir, de->d_name)) continue;
        char path[PATH_MAX];
        path_join(path, sizeof path, dir, de->d_name);
        struct stat st;
        if (lstat(path, &st) != 0) continue;
        int is_link = S_ISLNK(st.st_mode);
        int is_dir = S_ISDIR(st.st_mode);
        if (is_link) {
            struct stat ts;
            if (stat(path, &ts) == 0 && S_ISDIR(ts.st_mode)) is_dir = 1;
        }
        int descend = is_dir && !is_link;
        if (!sr_name_match(de->d_name, s->query)) {
            if (descend) sr_walk(s, path, depth + 1, visited);
            continue;
        }
        Entry *e = sr_push(s);
        if (!e) break;
        snprintf(e->name, sizeof e->name, "%s", de->d_name);
        snprintf(e->path, sizeof e->path, "%s", path);
        e->mode = st.st_mode;
        e->size = st.st_size;
        e->mtime = st.st_mtime;
        e->mtime_ns = st.st_mtim.tv_nsec;
        e->sort_mtime = st.st_mtime;
        e->is_dir = is_dir;
        e->is_link = is_link;
        entry_icon(e);
        entry_type(e);
        if (descend) sr_walk(s, path, depth + 1, visited);
    }
    closedir(d);
}

static int search_entry_cmp(const void *va, const void *vb)
{
    return entry_cmp_fields(va, vb, &search_sort_ctx);
}

static void wake_pipe_drain(int fd)
{
    if (fd < 0) return;
    unsigned char buf[128];
    while (read(fd, buf, sizeof buf) > 0) {}
}

static void search_wake_drain(void)
{
    wake_pipe_drain(search_wake[0]);
}

/* Move a finished scan into the App. Only ever called on the UI thread. */
static void search_install(App *a, SearchScan *s)
{
    int n = s->n;
    free(a->search_ents);
    a->search_ents = s->ents;
    a->n_search = s->n;
    a->cap_search = s->cap;
    a->search_truncated = s->truncated;
    a->search_pending = 0;
    s->ents = NULL;
    s->n = s->cap = 0;
    if (!s->sorted && n > 1)
        qsort(a->search_ents, (size_t)n, sizeof *a->search_ents, entry_cmp);
    search_rebuild(a, 0);
    a->dirty = 1;
}

/* Supersede any in-flight scan. The worker sees the new generation on its
 * next check and unwinds without waiting for us. */
static void search_cancel_pending(App *a)
{
    a->search_gen = atomic_fetch_add(&search_gen_counter, 1) + 1;
    atomic_store(&search_live_gen, a->search_gen);
    a->search_pending = 0;

    pthread_mutex_lock(&search_mu);
    SearchReq *r = search_req_head;
    search_req_head = search_req_tail = NULL;
    pthread_mutex_unlock(&search_mu);
    while (r) {
        SearchReq *next = r->next;
        free(r);
        r = next;
    }
}

static void search_collect(App *a)
{
    search_wake_drain();
    for (;;) {
        pthread_mutex_lock(&search_mu);
        SearchRes *res = search_res_head;
        if (res) {
            search_res_head = res->next;
            if (!search_res_head) search_res_tail = NULL;
        }
        pthread_mutex_unlock(&search_mu);
        if (!res) break;

        if (res->gen == a->search_gen && a->search_active) {
            SearchScan s;
            memset(&s, 0, sizeof s);
            s.gen = res->gen;
            s.ents = res->ents;
            s.n = res->n;
            s.cap = res->cap;
            s.truncated = res->truncated;
            s.sorted = 1;
            res->ents = NULL;
            search_install(a, &s);
        }
        free(res->ents);
        free(res);
    }

    /* A worker that aborted or hit an allocation failure still wakes us. */
    if (a->search_pending && atomic_load(&search_done_gen) == a->search_gen) {
        free(a->search_ents);
        a->search_ents = NULL;
        a->n_search = a->cap_search = 0;
        a->search_truncated = 0;
        a->search_pending = 0;
        search_rebuild(a, 0);
        a->dirty = 1;
    }
}

static void *search_thread_main(void *unused)
{
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&search_mu);
        while (!search_req_head && !atomic_load(&search_shutdown))
            pthread_cond_wait(&search_cv, &search_mu);
        SearchReq *r = search_req_head;
        if (!r) {
            pthread_mutex_unlock(&search_mu);
            break;
        }
        search_req_head = r->next;
        if (!search_req_head) search_req_tail = NULL;
        pthread_mutex_unlock(&search_mu);

        SearchScan s;
        memset(&s, 0, sizeof s);
        s.gen = r->gen;
        snprintf(s.cwd, sizeof s.cwd, "%s", r->cwd);
        snprintf(s.query, sizeof s.query, "%s", r->query);
        s.show_hidden = r->show_hidden;
        search_sort_ctx = r->sort;
        free(r);

        if (!sr_cancelled(&s)) {
            int visited = 0;
            sr_walk(&s, s.cwd, 0, &visited);
        }
        if (!sr_cancelled(&s)) {
            if (s.n > 1) {
                qsort(s.ents, (size_t)s.n, sizeof *s.ents, search_entry_cmp);
                s.sorted = 1;
            }
            SearchRes *res = calloc(1, sizeof *res);
            if (res) {
                res->gen = s.gen;
                res->ents = s.ents;
                res->n = s.n;
                res->cap = s.cap;
                res->truncated = s.truncated;
                pthread_mutex_lock(&search_mu);
                res->next = NULL;
                if (search_res_tail) search_res_tail->next = res;
                else search_res_head = res;
                search_res_tail = res;
                pthread_mutex_unlock(&search_mu);
                s.ents = NULL;
                s.n = s.cap = 0;
            }
        }
        atomic_store(&search_done_gen, s.gen);
        unsigned char byte = 1;
        if (search_wake[1] >= 0) (void)!write(search_wake[1], &byte, 1);
        sr_free(&s);
    }
    return NULL;
}

static void search_thread_start(void)
{
    atomic_store(&search_shutdown, 0);
    if (pipe2(search_wake, O_CLOEXEC | O_NONBLOCK) != 0) {
        search_wake[0] = search_wake[1] = -1;
        return;
    }
    if (pthread_create(&search_tid, NULL, search_thread_main, NULL) == 0) {
        search_thread_started = 1;
        return;
    }
    close(search_wake[0]);
    close(search_wake[1]);
    search_wake[0] = search_wake[1] = -1;
}

static void search_thread_stop(void)
{
    if (!search_thread_started) return;
    atomic_store(&search_shutdown, 1);
    pthread_cond_broadcast(&search_cv);
    pthread_join(search_tid, NULL);
    search_thread_started = 0;

    pthread_mutex_lock(&search_mu);
    while (search_req_head) {
        SearchReq *r = search_req_head;
        search_req_head = r->next;
        free(r);
    }
    search_req_tail = NULL;
    while (search_res_head) {
        SearchRes *r = search_res_head;
        search_res_head = r->next;
        free(r->ents);
        free(r);
    }
    search_res_tail = NULL;
    pthread_mutex_unlock(&search_mu);

    if (search_wake[0] >= 0) close(search_wake[0]);
    if (search_wake[1] >= 0) close(search_wake[1]);
    search_wake[0] = search_wake[1] = -1;
}

/* With an empty query there is nothing to hunt for, so stay in the current
 * folder instead of walking the whole tree just to match everything. */
static void search_build(App *a, const char *q)
{
    search_cancel_pending(a);
    free(a->search_ents);
    a->search_ents = NULL;
    a->n_search = a->cap_search = 0;
    a->search_truncated = 0;

    if (!q || !*q) {
        SearchScan s;
        memset(&s, 0, sizeof s);
        s.gen = a->search_gen;
        for (int i = 0; i < a->n_dir; i++) {
            Entry *e = sr_push(&s);
            if (!e) break;
            *e = a->dir_ents[i];
        }
        search_install(a, &s);
        return;
    }

    a->search_pending = 1;

    if (!search_thread_started) {
        SearchScan s;
        memset(&s, 0, sizeof s);
        s.gen = a->search_gen;
        snprintf(s.cwd, sizeof s.cwd, "%s", a->cwd);
        snprintf(s.query, sizeof s.query, "%s", q);
        s.show_hidden = a->show_hidden;
        int visited = 0;
        sr_walk(&s, s.cwd, 0, &visited);
        search_install(a, &s);
        return;
    }

    SearchReq *r = calloc(1, sizeof *r);
    if (!r) {
        a->search_pending = 0;
        search_rebuild(a, 0);
        return;
    }
    r->gen = a->search_gen;
    snprintf(r->cwd, sizeof r->cwd, "%s", a->cwd);
    snprintf(r->query, sizeof r->query, "%s", q);
    r->show_hidden = a->show_hidden;
    r->sort.sort_by = a->sort_by;
    r->sort.sort_desc = a->sort_desc;
    r->sort.group_by = a->group_by;

    pthread_mutex_lock(&search_mu);
    r->next = NULL;
    if (search_req_tail) search_req_tail->next = r;
    else search_req_head = r;
    search_req_tail = r;
    pthread_cond_signal(&search_cv);
    pthread_mutex_unlock(&search_mu);

    search_rebuild(a, 0);
    a->dirty = 1;
}

/* Directory shown under each result, relative to the folder being searched. */
static void search_rel_dir(const App *a, const Entry *e,
                           char *out, size_t n)
{
    const char *p = e->path;
    size_t cwd_len = strlen(a->cwd);
    if (!strncmp(p, a->cwd, cwd_len) && p[cwd_len] == '/')
        p += cwd_len + 1;
    const char *slash = strrchr(p, '/');
    if (slash && slash > p)
        snprintf(out, n, "%.*s", (int)(slash - p), p);
    else
        snprintf(out, n, ".");
}

static void search_keep_add(char **keep, int *n, const char *path)
{
    if (!path || !*path || *n >= SEARCH_KEEP_MAX) return;
    for (int i = 0; i < *n; i++)
        if (keep[i] && !strcmp(keep[i], path)) return;
    keep[*n] = strdup(path);
    if (keep[*n]) (*n)++;
}

static void search_rebuild(App *a, int reset)
{
    Entry *src = a->search_active ? a->search_ents : a->dir_ents;
    int nsrc = a->search_active ? a->n_search : a->n_dir;
    if (a->search_active) a->view = VIEW_LIST;

    /* Selection is tracked by path: filtering must not leave stale indices. */
    char **keep = calloc(SEARCH_KEEP_MAX, sizeof *keep);
    int nkeep = 0;
    char sel_path[PATH_MAX] = { 0 }, anchor_path[PATH_MAX] = { 0 };
    char ctx_path[PATH_MAX] = { 0 };
    if (!reset && keep) {
        if (a->sel >= 0 && a->sel < a->n_ents)
            snprintf(sel_path, sizeof sel_path, "%s", a->ents[a->sel].path);
        if (a->anchor >= 0 && a->anchor < a->n_ents)
            snprintf(anchor_path, sizeof anchor_path, "%s",
                     a->ents[a->anchor].path);
        if (a->ctx_kind == CTX_FILE && a->ctx_index >= 0 &&
            a->ctx_index < a->n_ents)
            snprintf(ctx_path, sizeof ctx_path, "%s",
                     a->ents[a->ctx_index].path);
        search_keep_add(keep, &nkeep, sel_path);
        if (a->selected)
            for (int i = 0; i < a->n_ents && nkeep < SEARCH_KEEP_MAX; i++)
                if (a->selected[i])
                    search_keep_add(keep, &nkeep, a->ents[i].path);
    }

    if (a->cap_ents < nsrc) {
        int cap = a->cap_ents > 0 ? a->cap_ents : 256;
        while (cap < nsrc) cap *= 2;
        Entry *n = realloc(a->ents, (size_t)cap * sizeof *n);
        if (!n) {
            for (int i = 0; i < nkeep; i++) free(keep[i]);
            free(keep);
            return;
        }
        a->ents = n;
        a->cap_ents = cap;
    }

    a->n_ents = 0;
    for (int i = 0; i < nsrc; i++) {
        Entry *s = &src[i];
        if (!search_match(s, a->search)) continue;
        Entry *d = &a->ents[a->n_ents++];
        *d = *s;
        sort_stable_apply(a, d);
    }

    free(a->selected);
    a->selected = calloc((size_t)(a->n_ents > 0 ? a->n_ents : 1), 1);
    a->n_selected = 0;
    int sel = -1, anchor = -1, ctx = -1;
    for (int i = 0; i < a->n_ents; i++) {
        const char *path = a->ents[i].path;
        for (int k = 0; k < nkeep; k++) {
            if (!keep[k] || strcmp(path, keep[k])) continue;
            a->selected[i] = 1;
            a->n_selected++;
            break;
        }
        if (sel_path[0] && !strcmp(path, sel_path)) sel = i;
        if (!anchor_path[0]) {
            if (sel >= 0) anchor = sel;
        } else if (!strcmp(path, anchor_path)) anchor = i;
        if (ctx_path[0] && !strcmp(path, ctx_path)) ctx = i;
    }
    a->sel = sel;
    a->anchor = anchor >= 0 ? anchor : sel;
    if (a->ctx_kind == CTX_FILE) a->ctx_index = ctx;

    a->scroll = 0;
    a->drag_select = 0;
    a->sb_drag = 0;
    a->dirty = 1;

    for (int i = 0; i < nkeep; i++) free(keep[i]);
    free(keep);
}

static void search_start(App *a)
{
    if (!a->search_active) {
        a->saved_view = a->view;
        a->search_active = 1;
    }
    a->editing_path = 0;
    a->searching = 1;
    a->search[0] = '\0';
    a->search_cursor = 0;
    search_build(a, a->search);
    search_caret_reset(a);
}

static void search_stop(App *a)
{
    if (!a->search_active && !a->searching) return;
    search_cancel_pending(a);
    a->searching = 0;
    a->search_active = 0;
    a->search[0] = '\0';
    a->search_cursor = 0;
    a->search_truncated = 0;
    a->view = a->saved_view;
    free(a->search_ents);
    a->search_ents = NULL;
    a->n_search = a->cap_search = 0;
    search_rebuild(a, 0);
}

static void search_sort(App *a)
{
    /* Resubmit so the worker's sort snapshot matches the new setting. */
    if (a->search_active) {
        search_build(a, a->search);
        return;
    }
    if (a->n_dir > 1)
        qsort(a->dir_ents, (size_t)a->n_dir, sizeof *a->dir_ents, entry_cmp);
    search_rebuild(a, 0);
}

/* Enter/double-click on a result: open its containing folder and highlight
 * the result there, even when the result itself is a folder. */
static void search_accept_path(App *a, const char *path)
{
    if (!a->search_active || !path || !*path) return;
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) *slash = '\0';
    else snprintf(dir, sizeof dir, "/");
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    snprintf(a->pending_select, sizeof a->pending_select, "%s", base);
    a->pending_select_stage = 0;
    navigate(a, dir, 1);
    apply_pending_select(a);
    a->pending_select[0] = '\0';
    a->dirty = 1;
}

/* ---- drives: libudisks2 for enumeration and mount operations ---------
 *
 * No lsblk parsing and no process spawn. UDisksClient gives us stable object
 * paths, D-Bus change signals and async mount/unmount/eject calls; the
 * privileged work still happens in udisksd behind polkit. */
static void drives_mark_dirty(gpointer user_data)
{
    App *a = user_data;
    if (!a) return;
    a->drives_dirty = 1;
    a->dirty = 1;
}

static void drives_changed_cb(GDBusObjectManager *manager,
                              GDBusObject *object, gpointer user_data)
{
    (void)manager; (void)object;
    drives_mark_dirty(user_data);
}

static void drives_iface_cb(GDBusObjectManager *manager, GDBusObject *object,
                            GDBusInterface *interface, gpointer user_data)
{
    (void)manager; (void)object; (void)interface;
    drives_mark_dirty(user_data);
}

static void drives_props_changed_cb(GDBusObjectManagerClient *manager,
                                    GDBusObjectProxy *object_proxy,
                                    GDBusProxy *interface_proxy,
                                    GVariant *changed_properties,
                                    const gchar *const *invalidated_properties,
                                    gpointer user_data)
{
    (void)manager; (void)object_proxy; (void)interface_proxy;
    (void)changed_properties; (void)invalidated_properties;
    drives_mark_dirty(user_data);
}

static void udisks_init(App *a)
{
    a->dbus_ctx = g_main_context_new();
    /* UDisksClient and its proxies attach to the thread-default context. */
    g_main_context_push_thread_default(a->dbus_ctx);

    GError *err = NULL;
    a->udisks = udisks_client_new_sync(NULL, &err);
    if (!a->udisks) {
        fprintf(stderr, "jtfiles: udisks2 unavailable: %s\n",
                err ? err->message : "unknown error");
        if (err) g_error_free(err);
        return;
    }

    GDBusObjectManager *om = udisks_client_get_object_manager(a->udisks);
    if (om) {
        g_signal_connect(om, "object-added",
                         G_CALLBACK(drives_changed_cb), a);
        g_signal_connect(om, "object-removed",
                         G_CALLBACK(drives_changed_cb), a);
        g_signal_connect(om, "interface-added",
                         G_CALLBACK(drives_iface_cb), a);
        g_signal_connect(om, "interface-removed",
                         G_CALLBACK(drives_iface_cb), a);
        g_signal_connect(om, "interface-proxy-properties-changed",
                         G_CALLBACK(drives_props_changed_cb), a);
    }
    /* UDisksClient may already have queued changes before we connected. */
    a->drives_dirty = 1;
}

static void drive_refresh(App *a)
{
    a->n_drives = 0;
    GDBusObjectManager *om = a->udisks ?
                             udisks_client_get_object_manager(a->udisks) : NULL;
    GList *objects = om ? g_dbus_object_manager_get_objects(om) : NULL;

    for (GList *l = objects; l && a->n_drives < 48; l = l->next) {
        UDisksObject *obj = UDISKS_OBJECT(l->data);
        UDisksBlock *block = udisks_object_peek_block(obj);
        if (!block || udisks_block_get_hint_ignore(block)) continue;
        if (udisks_object_peek_loop(obj) || udisks_object_peek_swapspace(obj))
            continue;

        const char *dev = udisks_block_get_device(block);
        if (!dev || !*dev || dev[0] != '/') continue;

        const char *fstype = udisks_block_get_id_type(block);
        if (fstype && !strcmp(fstype, "swap")) continue;

        UDisksFilesystem *fs = udisks_object_peek_filesystem(obj);
        int is_part = udisks_object_peek_partition(obj) != NULL;
        int is_volume = udisks_object_peek_encrypted(obj) != NULL ||
                        udisks_object_peek_mdraid(obj) != NULL;

        UDisksDrive *drive = a->udisks ?
                             udisks_client_get_drive_for_block(a->udisks, block) : NULL;
        int removable = drive && (udisks_drive_get_removable(drive) ||
                                  udisks_drive_get_media_removable(drive));
        int is_optical = drive && udisks_drive_get_optical(drive);
        if (strstr(dev, "/sr") || strstr(dev, "/cdrom")) is_optical = 1;

        /* Keep every volume (mounted or not).  A whole disk is only useful
         * here if it is removable/optical or holds a filesystem directly. */
        if (!is_part && !is_volume && !fs && !(removable || is_optical)) {
            if (drive) g_object_unref(drive);
            continue;
        }

        const char *const *mps = fs ? udisks_filesystem_get_mount_points(fs) : NULL;
        const char *mount = mps && mps[0] ? mps[0] : "";
        int mounted = mount[0] != '\0';

        Drive *d = &a->drives[a->n_drives++];
        memset(d, 0, sizeof *d);
        snprintf(d->dev, sizeof d->dev, "%s", dev);
        snprintf(d->object, sizeof d->object, "%s",
                 g_dbus_proxy_get_object_path(G_DBUS_PROXY(block)));
        if (drive)
            snprintf(d->drive_object, sizeof d->drive_object, "%s",
                     g_dbus_proxy_get_object_path(G_DBUS_PROXY(drive)));

        const char *label = udisks_block_get_id_label(block);
        snprintf(d->label, sizeof d->label, "%s", label ? label : "");
        if (!d->label[0] && mounted && strcmp(mount, "/"))
            snprintf(d->label, sizeof d->label, "%s", base_name(mount));
        if (!d->label[0])
            snprintf(d->label, sizeof d->label, "%s",
                     removable ? "Removable Disk" : "Local Disk");

        snprintf(d->mount, sizeof d->mount, "%s", mount);
        snprintf(d->fstype, sizeof d->fstype, "%s", fstype ? fstype : "");
        if (drive) {
            const char *model = udisks_drive_get_model(drive);
            const char *vendor = udisks_drive_get_vendor(drive);
            snprintf(d->model, sizeof d->model, "%s",
                     model && *model ? model : (vendor ? vendor : ""));
            g_object_unref(drive);
        }
        char size_buf[64];
        fmt_size(size_buf, sizeof size_buf,
                 (off_t)udisks_block_get_size(block));
        snprintf(d->size, sizeof d->size, "%s", size_buf);
        d->removable = removable;
        d->is_optical = is_optical;
        d->mounted = mounted;
        if (d->is_optical)
            snprintf(d->icon, sizeof d->icon, "%s", "drive-optical");
        else if (d->removable)
            snprintf(d->icon, sizeof d->icon, "%s", "drive-removable-media-usb");
        else
            snprintf(d->icon, sizeof d->icon, "%s", "drive-harddisk");

        if (mounted) {
            struct statvfs sv;
            if (statvfs(mount, &sv) == 0 && sv.f_blocks > 0) {
                d->used = 1.0 - (double)sv.f_bavail / (double)sv.f_blocks;
                char buf[64];
                fmt_size(buf, sizeof buf,
                         (off_t)sv.f_bavail * (off_t)sv.f_frsize);
                snprintf(d->avail, sizeof d->avail, "%s free", buf);
            }
        }
    }
    if (objects) g_list_free_full(objects, g_object_unref);

    /* Sidebar highlight is stored by device, not by row number. */
    a->sidebar_drive = -1;
    if (a->sidebar_drive_dev[0]) {
        for (int i = 0; i < a->n_drives; i++) {
            if (!strcmp(a->drives[i].dev, a->sidebar_drive_dev)) {
                a->sidebar_drive = i;
                break;
            }
        }
        if (a->ctx_kind == CTX_DRIVE) a->ctx_index = a->sidebar_drive;
    }

    /* Open a drive as soon as the mount shows up in udisks.  Matching by
     * device keeps this working even when the callback's object path or mount
     * point is not in the refreshed list yet. */
    if (a->pending_mount_dev[0]) {
        for (int i = 0; i < a->n_drives; i++) {
            Drive *d = &a->drives[i];
            if (!d->mounted || !d->mount[0] ||
                strcmp(d->dev, a->pending_mount_dev)) continue;
            char path[PATH_MAX];
            snprintf(path, sizeof path, "%s", d->mount);
            struct stat st;
            if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
                a->pending_mount_dev[0] = '\0';
                navigate(a, path, 1);
            }
            break;
        }
    }
    a->dirty = 1;
}

static void job_release(Job *j)
{
    if (j->proxy) { g_object_unref(j->proxy); j->proxy = NULL; }
    if (j->cancel) { g_object_unref(j->cancel); j->cancel = NULL; }
    j->active = 0;
    j->done = 0;
}

static void drive_op_done(GObject *source, GAsyncResult *result, gpointer data)
{
    Job *j = data;
    GError *err = NULL;
    j->code = 1;

    if (j->op == 0) {
        gchar *path = NULL;
        if (udisks_filesystem_call_mount_finish(UDISKS_FILESYSTEM(source),
                                                &path, result, &err)) {
            j->code = 0;
            if (path) {
                snprintf(j->mount, sizeof j->mount, "%s", path);
                snprintf(j->result, sizeof j->result, "Mounted %s at %s",
                         j->dev, path);
            } else {
                snprintf(j->result, sizeof j->result, "Mounted %s", j->dev);
            }
        }
        if (path) g_free(path);
    } else if (j->op == 1) {
        if (udisks_filesystem_call_unmount_finish(UDISKS_FILESYSTEM(source),
                                                  result, &err)) {
            j->code = 0;
            snprintf(j->result, sizeof j->result, "Unmounted %s", j->dev);
        }
    } else {
        if (udisks_drive_call_eject_finish(UDISKS_DRIVE(source),
                                           result, &err)) {
            j->code = 0;
            snprintf(j->result, sizeof j->result, "Ejected %s", j->dev);
        }
    }

    if (err) {
        snprintf(j->result, sizeof j->result, "%s", err->message);
        g_error_free(err);
    }
    /* Keep active set until job_release() so the slot stays reserved and
     * jobs_dispatch() can finish and release it on the Wayland tick. */
    j->done = 1;
    if (j->app) {
        j->app->drives_dirty = 1;
        j->app->dirty = 1;
    }
}

static void job_finish(App *a, Job *j)
{
    char msg[512];
    snprintf(msg, sizeof msg, "%s", j->result);
    if (!msg[0]) snprintf(msg, sizeof msg, "%s", j->code ? "Failed" : "Done");
    status_set(a, "%s: %s", j->dev, msg);
    drive_refresh(a);

    /* Polkit may hold the mount call for a while. drive_refresh() above opens
     * the drive as soon as the mount appears. If the udisks callback returned
     * a mount point before the list refresh saw it, use that as a fallback. */
    if (j->op == 0 && j->code == 0 && j->dev[0] &&
        a->pending_mount_dev[0] && !strcmp(a->pending_mount_dev, j->dev)) {
        char path[PATH_MAX] = "";
        for (int i = 0; i < a->n_drives; i++) {
            Drive *d = &a->drives[i];
            if (d->mounted && d->mount[0] &&
                (!strcmp(d->dev, j->dev) ||
                 (d->object[0] && j->object[0] &&
                  !strcmp(d->object, j->object)))) {
                snprintf(path, sizeof path, "%s", d->mount);
                break;
            }
        }
        if (!path[0] && j->mount[0])
            snprintf(path, sizeof path, "%s", j->mount);
        struct stat st;
        if (path[0] && stat(path, &st) == 0 && S_ISDIR(st.st_mode))
            navigate(a, path, 1);
    }
    /* A failed mount must not open a drive mounted later by something else. */
    if (j->op == 0 && a->pending_mount_dev[0] &&
        !strcmp(a->pending_mount_dev, j->dev))
        a->pending_mount_dev[0] = '\0';
    job_release(j);
}

/* Unmounting the folder we are currently viewing leaves a->cwd pointing into
 * a filesystem that is about to disappear.  The inotify watch and the next
 * reload then chase a stale path; step out to the mount point's parent first. */
static int cwd_on_mount(const App *a, const char *mount)
{
    if (!mount || !mount[0] || !strcmp(mount, "/")) return 0;
    size_t n = strlen(mount);
    return !strncmp(a->cwd, mount, n) &&
           (a->cwd[n] == '\0' || a->cwd[n] == '/');
}

static void leave_mount_dir(App *a, const char *mount)
{
    if (!cwd_on_mount(a, mount)) return;
    char parent[PATH_MAX];
    snprintf(parent, sizeof parent, "%s", mount);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) *slash = '\0';
    else snprintf(parent, sizeof parent, "%s",
                  getenv("HOME") ? getenv("HOME") : "/");
    navigate(a, parent, 1);
}

static void drive_job(App *a, Drive *d, int op)
{
    if (!a->udisks) { status_set(a, "udisks2 is unavailable"); return; }

    for (unsigned i = 0; i < sizeof a->jobs / sizeof a->jobs[0]; i++) {
        Job *j = &a->jobs[i];
        if (j->active && d->object[0] && !strcmp(j->object, d->object)) {
            status_set(a, "Already working on %s", d->dev);
            return;
        }
    }
    int idx = -1;
    for (unsigned i = 0; i < sizeof a->jobs / sizeof a->jobs[0]; i++) {
        if (!a->jobs[i].active && !a->jobs[i].proxy) { idx = (int)i; break; }
    }
    if (idx < 0) { status_set(a, "Too many pending drive operations"); return; }

    Job *j = &a->jobs[idx];
    memset(j, 0, sizeof *j);
    j->app = a;
    j->op = op;
    snprintf(j->dev, sizeof j->dev, "%s", d->dev);
    snprintf(j->object, sizeof j->object, "%s", d->object);
    snprintf(j->drive_object, sizeof j->drive_object, "%s", d->drive_object);

    /* The proxy refs are passed to the callbacks via j->proxy and held until
     * job_finish(), so the object stays alive while polkit is prompting. */
    if (op == 0 || op == 1) {
        UDisksObject *obj = udisks_client_get_object(a->udisks, d->object);
        if (obj) {
            j->proxy = udisks_object_get_filesystem(obj);
            g_object_unref(obj);
        }
        if (!j->proxy) {
            status_set(a, "%s has no filesystem to %s", d->dev,
                       op == 0 ? "mount" : "unmount");
            return;
        }
    } else {
        UDisksObject *obj = udisks_client_get_object(a->udisks,
                                                      d->drive_object);
        if (obj) {
            j->proxy = udisks_object_get_drive(obj);
            g_object_unref(obj);
        }
        if (!j->proxy) {
            status_set(a, "%s cannot be ejected", d->dev);
            return;
        }
    }

    j->cancel = g_cancellable_new();
    j->active = 1;
    if (op != 0) leave_mount_dir(a, d->mount);
    if (op == 0)
        snprintf(a->pending_mount_dev, sizeof a->pending_mount_dev,
                 "%s", d->dev);
    GVariant *opts = g_variant_new("a{sv}", NULL); /* floating, consumed by call */
    status_set(a, "%s %s…", op == 0 ? "Mounting" :
               (op == 1 ? "Unmounting" : "Ejecting"), d->dev);

    if (op == 0)
        udisks_filesystem_call_mount(UDISKS_FILESYSTEM(j->proxy), opts,
                                     j->cancel, drive_op_done, j);
    else if (op == 1)
        udisks_filesystem_call_unmount(UDISKS_FILESYSTEM(j->proxy), opts,
                                       j->cancel, drive_op_done, j);
    else
        udisks_drive_call_eject(UDISKS_DRIVE(j->proxy), opts,
                                j->cancel, drive_op_done, j);
}

static void jobs_dispatch(App *a)
{
    for (unsigned i = 0; i < sizeof a->jobs / sizeof a->jobs[0]; i++) {
        Job *j = &a->jobs[i];
        if (j->active && j->done) job_finish(a, j);
    }
}

/* ---- generic background launch ------------------------------------ */

static void spawn_detached(const char *const argv[])
{
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
}

static void open_path(const char *path)
{
    const char *av[] = { "xdg-open", path, NULL };
    spawn_detached(av);
}

/* ------------------------------------------------------------------ */
/*  File operations                                                    */
/* ------------------------------------------------------------------ */

static int path_unique(const char *cwd, const char *src,
                       char *out, size_t n, int copy)
{
    const char *base = base_name(src);
    snprintf(out, n, "%s/%s", cwd, base);
    struct stat st;
    if (stat(out, &st) != 0) return 0;
    const char *dot = strrchr(base, '.');
    size_t stem = dot && dot != base ? (size_t)(dot - base) : strlen(base);
    const char *ext = dot && dot != base ? dot : "";
    for (int i = 2; i < 1000; i++) {
        if (copy && i == 2) snprintf(out, n, "%s/%.*s (copy)%s",
                                     cwd, (int)stem, base, ext);
        else snprintf(out, n, "%s/%.*s (%d)%s",
                      cwd, (int)stem, base, i, ext);
        if (stat(out, &st) != 0) return 0;
    }
    return -1;
}

static int remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (!d) return -1;
        struct dirent *de;
        while ((de = readdir(d))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            char p[PATH_MAX];
            path_join(p, sizeof p, path, de->d_name);
            remove_tree(p);
        }
        closedir(d);
        return rmdir(path);
    }
    return unlink(path);
}

static int selected_indices(App *a, int *out, int max)
{
    int n = 0;
    for (int i = 0; i < a->n_ents && n < max; i++)
        if (a->selected[i]) out[n++] = i;
    if (n == 0 && a->sel >= 0 && a->sel < a->n_ents) { out[0] = a->sel; n = 1; }
    return n;
}

static int mod_active(App *a, const char *name)
{
    return a->xkb_state &&
           xkb_state_mod_name_is_active(a->xkb_state, name,
                                        XKB_STATE_MODS_EFFECTIVE) > 0;
}

static void select_none(App *a)
{
    post_xfer_disarm(a);
    if (a->selected && a->n_ents > 0)
        memset(a->selected, 0, (size_t)a->n_ents);
    a->n_selected = 0;
}

static void select_one(App *a, int idx)
{
    if (!a->selected || idx < 0 || idx >= a->n_ents) return;
    select_none(a);
    a->selected[idx] = 1;
    a->n_selected = 1;
    a->sel = idx;
    a->anchor = idx;
}

static void select_toggle(App *a, int idx)
{
    post_xfer_disarm(a);
    if (!a->selected || idx < 0 || idx >= a->n_ents) return;
    if (a->selected[idx]) {
        a->selected[idx] = 0;
        if (a->n_selected > 0) a->n_selected--;
    } else {
        a->selected[idx] = 1;
        a->n_selected++;
    }
    a->sel = idx;
    a->anchor = idx;
}

static void select_range(App *a, int idx)
{
    if (!a->selected || idx < 0 || idx >= a->n_ents) return;
    int from = a->anchor >= 0 && a->anchor < a->n_ents ? a->anchor : idx;
    int lo = from < idx ? from : idx;
    int hi = from > idx ? from : idx;
    select_none(a);
    for (int i = lo; i <= hi; i++) {
        a->selected[i] = 1;
        a->n_selected++;
    }
    a->sel = idx;
}

static void xfer_window_open(App *a);
static void xfer_window_schedule(App *a);
static void xfer_window_maybe_open(App *a);
static void xfer_window_close(App *a);
static void xfer_draw(App *a);
static void xfer_poll(App *a);
static void dialog_window_open(App *a);
static void dialog_window_close(App *a);
static void dialog_window_draw(App *a);
static void dialog_clear(App *a);
static void dialog_open(App *a, int type, const char *title,
                        const char *text, const char *path);
static void state_save(App *a);
static void launch_app(App *a, int index, const char *path);
static int default_app_set(App *a, const char *mime, const char *id);

typedef struct {
    int fd;
    long long items, bytes;
} XferCtx;

static void xfer_sendf(int fd, const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof line) n = (int)sizeof line - 1;
    line[n] = '\n';
    ssize_t ignored = write(fd, line, (size_t)n + 1);
    (void)ignored;
}

static void xfer_scan(const char *path, long long *items, long long *bytes)
{
    struct stat st;
    if (lstat(path, &st) != 0) return;
    (*items)++;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (!d) return;
        struct dirent *de;
        while ((de = readdir(d))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            char p[PATH_MAX];
            path_join(p, sizeof p, path, de->d_name);
            xfer_scan(p, items, bytes);
        }
        closedir(d);
    } else if (S_ISREG(st.st_mode)) {
        *bytes += (long long)st.st_size;
    }
}

static void xfer_name(char *out, size_t n, const char *name)
{
    size_t k = 0;
    for (const char *p = name; *p && k + 1 < n; p++)
        out[k++] = (unsigned char)*p < 0x20 || (unsigned char)*p > 0x7E ?
                   '_' : *p;
    out[k] = '\0';
}

static int xfer_copy_file(const char *src, const char *dst, XferCtx *c)
{
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) return -1;
    struct stat st;
    if (fstat(in, &st) != 0) { close(in); return -1; }
    int out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                   st.st_mode & 0777);
    if (out < 0) { close(in); return -1; }
    char buf[65536];
    long long since_report = 0, wrote = 0;
    ssize_t r;
    while ((r = read(in, buf, sizeof buf)) > 0) {
        ssize_t off = 0;
        while (off < r) {
            ssize_t w = write(out, buf + off, (size_t)(r - off));
            if (w < 0) { close(in); close(out); return -1; }
            off += w;
            wrote += (long long)w;
            c->bytes += (long long)w;
            since_report += (long long)w;
        }
        if (since_report >= 1048576) {
            xfer_sendf(c->fd, "B %lld", c->bytes);
            since_report = 0;
        }
    }
    int bad = r < 0;
    close(in);
    close(out);
    if (bad) return -1;
    (void)wrote;
    c->items++;
    xfer_sendf(c->fd, "P %lld %lld", c->items, c->bytes);
    return 0;
}

static int xfer_copy_tree(const char *src, const char *dst, XferCtx *c)
{
    struct stat st;
    if (lstat(src, &st) != 0) return -1;
    if (S_ISLNK(st.st_mode)) {
        char target[PATH_MAX];
        ssize_t n = readlink(src, target, sizeof target - 1);
        if (n < 0) return -1;
        target[n] = '\0';
        if (symlink(target, dst) != 0) return -1;
        c->items++;
        xfer_sendf(c->fd, "P %lld %lld", c->items, c->bytes);
        return 0;
    }
    if (S_ISDIR(st.st_mode)) {
        if (mkdir(dst, st.st_mode & 0777) != 0) return -1;
        c->items++;
        xfer_sendf(c->fd, "P %lld %lld", c->items, c->bytes);
        DIR *d = opendir(src);
        if (!d) return -1;
        struct dirent *de;
        int bad = 0;
        while ((de = readdir(d))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            char s[PATH_MAX], t[PATH_MAX];
            path_join(s, sizeof s, src, de->d_name);
            path_join(t, sizeof t, dst, de->d_name);
            if (xfer_copy_tree(s, t, c) != 0) bad = 1;
        }
        closedir(d);
        return bad ? -1 : 0;
    }
    return xfer_copy_file(src, dst, c);
}

/* The copy child re-execs this binary with --xfer-child, so it never inherits
 * locked allocator state from the thumbnail worker threads. The request (cut
 * flag and path pairs) is length-framed over stdin; progress goes to stdout. */
static int xfer_write_all(int fd, const void *buf, size_t n)
{
    const unsigned char *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (w == 0) return 0;
        p += w;
        n -= (size_t)w;
    }
    return 1;
}

static int xfer_write_u32(int fd, uint32_t v)
{
    return xfer_write_all(fd, &v, sizeof v);
}

static int xfer_read_path(char *out, size_t cap)
{
    uint32_t len;
    if (fread(&len, sizeof len, 1, stdin) != 1 || len == 0 || len > cap)
        return 0;
    return fread(out, 1, len, stdin) == len;
}

/* Runs in the forked/exec'd child. Only talks to the parent through pipes. */
static void xfer_child(int fd, int cut,
                       char (*srcs)[PATH_MAX], char (*dsts)[PATH_MAX], int n)
{
    long long item_bytes[64] = { 0 };
    long long total_items = 0, total_bytes = 0;
    for (int i = 0; i < n; i++) {
        xfer_scan(srcs[i], &total_items, &item_bytes[i]);
        total_bytes += item_bytes[i];
    }
    xfer_sendf(fd, "T %lld %lld", total_items, total_bytes);

    XferCtx ctx = { .fd = fd };
    int done = 0, failed = 0;
    for (int i = 0; i < n; i++) {
        char name[NAME_MAX + 1];
        xfer_name(name, sizeof name, base_name(dsts[i]));
        xfer_sendf(fd, "N %s", name);

        if (cut && rename(srcs[i], dsts[i]) == 0) {
            ctx.items++;
            ctx.bytes += item_bytes[i];
            xfer_sendf(fd, "P %lld %lld", ctx.items, ctx.bytes);
            done++;
            continue;
        }
        if (xfer_copy_tree(srcs[i], dsts[i], &ctx) == 0 &&
            (!cut || remove_tree(srcs[i]) == 0)) {
            done++;
        } else {
            failed++;
        }
    }
    xfer_sendf(fd, "D %d %d", done, failed);
    _exit(failed ? 1 : 0);
}

/* Progress-aware removal for the permanent-delete child. Directories are
 * counted after rmdir() succeeds, so P never reports work that failed. */
static int xfer_delete_tree(const char *path, XferCtx *c)
{
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (!d) return -1;
        struct dirent *de;
        int bad = 0;
        while ((de = readdir(d))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            char child[PATH_MAX];
            path_join(child, sizeof child, path, de->d_name);
            if (xfer_delete_tree(child, c) != 0) bad = 1;
        }
        closedir(d);
        if (rmdir(path) != 0) return -1;
        c->items++;
        xfer_sendf(c->fd, "P %lld %lld", c->items, c->bytes);
        return bad ? -1 : 0;
    }
    if (unlink(path) != 0) return -1;
    c->items++;
    if (S_ISREG(st.st_mode)) c->bytes += (long long)st.st_size;
    xfer_sendf(c->fd, "P %lld %lld", c->items, c->bytes);
    return 0;
}

static char *url_encode(const char *s)
{
    size_t cap = strlen(s) * 3 + 1;
    char *out = malloc(cap);
    if (!out) return NULL;
    size_t k = 0;
    for (const char *p = s; *p; p++) {
        if (isalnum((unsigned char)*p) || strchr("/-_.~", *p)) out[k++] = *p;
        else {
            snprintf(out + k, cap - k, "%%%02X", (unsigned char)*p);
            k += 3;
        }
    }
    out[k] = '\0';
    return out;
}

/* Inverse of url_encode(), used to read Path= from .trashinfo files. */
static char *url_decode(const char *s)
{
    size_t len = strlen(s);
    char *out = malloc(len + 1);
    if (!out) return NULL;
    size_t k = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '%' && p[1] && p[2]) {
            int hi = isxdigit(p[1]) ?
                     (p[1] <= '9' ? p[1] - '0' : tolower(p[1]) - 'a' + 10) : -1;
            int lo = isxdigit(p[2]) ?
                     (p[2] <= '9' ? p[2] - '0' : tolower(p[2]) - 'a' + 10) : -1;
            if (hi >= 0 && lo >= 0) {
                out[k++] = (char)((hi << 4) | lo);
                p += 2;
                continue;
            }
        }
        out[k++] = (char)*p;
    }
    out[k] = '\0';
    return out;
}

/* Resolve the XDG Trash directories. Honors $XDG_DATA_HOME, falling back to
 * ~/.local/share. Both the sidebar Trash entry and delete use this so the
 * navigation target and the delete target can never diverge. */
static int trash_dirs(char *files, size_t files_cap,
                      char *info, size_t info_cap)
{
    const char *home = getenv("HOME");
    if (!home || !*home) return -1;
    const char *xdg = getenv("XDG_DATA_HOME");
    char base[PATH_MAX];
    if (xdg && *xdg == '/') snprintf(base, sizeof base, "%s", xdg);
    else snprintf(base, sizeof base, "%s/.local/share", home);
    if (files) snprintf(files, files_cap, "%s/Trash/files", base);
    if (info) snprintf(info, info_cap, "%s/Trash/info", base);
    return 0;
}

static int trash_files_dir(char *out, size_t cap)
{
    return trash_dirs(out, cap, NULL, 0);
}

static int trash_mkdir_p(const char *path);

static int trash_ensure(void)
{
    char files[PATH_MAX], info[PATH_MAX];
    if (trash_dirs(files, sizeof files, info, sizeof info) != 0) return -1;
    if (trash_mkdir_p(files) != 0 || trash_mkdir_p(info) != 0) return -1;
    return 0;
}

/* Minimal mkdir -p (leaf included) with private 0700 permissions. */
static int trash_mkdir_p(const char *path)
{
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (!len || len >= sizeof tmp) return -1;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0700) != 0 && errno != EEXIST) { *p = '/'; return -1; }
        *p = '/';
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int trash_remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path) == 0 ? 0 : -1;
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *de;
    int bad = 0;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char child[PATH_MAX];
        path_join(child, sizeof child, path, de->d_name);
        if (trash_remove_tree(child) != 0) bad = 1;
    }
    closedir(d);
    if (rmdir(path) != 0) bad = 1;
    return bad ? -1 : 0;
}

/* Runs in the exec'd filesystem child, never on the UI thread. When Trash is
 * on another filesystem, xfer_copy_tree() reports progress through the same
 * pipe the copy/move worker uses, so a 100 MB delete no longer freezes the
 * window. */
static int trash_path_ex(const char *path, XferCtx *c,
                         long long item_count, long long item_bytes)
{
    char files[PATH_MAX], info[PATH_MAX];
    if (trash_dirs(files, sizeof files, info, sizeof info) != 0) return -1;
    if (trash_mkdir_p(files) != 0 || trash_mkdir_p(info) != 0) return -1;

    /* Keep the lexical path (important for symlinks) rather than realpath's
     * target, so a restored item lands where it originally lived. */
    char abs[PATH_MAX];
    if (path[0] == '/') {
        snprintf(abs, sizeof abs, "%s", path);
    } else {
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof cwd)) path_join(abs, sizeof abs, cwd, path);
        else snprintf(abs, sizeof abs, "%s", path);
    }
    const char *base = base_name(abs);
    char dest[PATH_MAX], meta[PATH_MAX];
    for (int i = 0; i < 1000; i++) {
        if (i == 0) snprintf(dest, sizeof dest, "%s/%s", files, base);
        else snprintf(dest, sizeof dest, "%s/%s.%d", files, base, i);
        if (access(dest, F_OK) != 0) break;
    }
    if (rename(path, dest) != 0) {
        if (errno != EXDEV) return -1;
        if (xfer_copy_tree(path, dest, c) != 0) {
            trash_remove_tree(dest);
            return -1;
        }
        if (trash_remove_tree(path) != 0) return -1;
    } else {
        c->items += item_count;
        c->bytes += item_bytes;
        xfer_sendf(c->fd, "P %lld %lld", c->items, c->bytes);
    }

    snprintf(meta, sizeof meta, "%s/%s.trashinfo", info, base_name(dest));
    FILE *f = fopen(meta, "w");
    if (!f) {
        trash_remove_tree(dest);   /* stranded file without metadata */
        return -1;
    }
    char *enc = url_encode(abs);
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    fprintf(f, "[Trash Info]\nPath=%s\nDeletionDate=%04d-%02d-%02dT%02d:%02d:%02d\n",
            enc ? enc : abs, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
            tm.tm_hour, tm.tm_min, tm.tm_sec);
    free(enc);
    if (fclose(f) != 0) {
        unlink(meta);
        trash_remove_tree(dest);
        return -1;
    }
    return 0;
}

static void path_dirname(const char *path, char *out, size_t n);

/* Read the original absolute path back from the .trashinfo written by
 * trash_path_ex().  Reject relative/traversal paths so a hand-edited metadata
 * file cannot move an item outside the filesystem's intended restore target. */
static int trash_original_path(const char *trash_path, char *out, size_t n)
{
    char files[PATH_MAX], info[PATH_MAX], meta[PATH_MAX];
    if (trash_dirs(files, sizeof files, info, sizeof info) != 0) return -1;
    snprintf(meta, sizeof meta, "%s/%s.trashinfo", info, base_name(trash_path));

    FILE *f = fopen(meta, "r");
    if (!f) return -1;
    char buf[8192];
    size_t len = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[len] = '\0';

    char *line = strstr(buf, "Path=");
    if (!line) return -1;
    if (line > buf && line[-1] != '\n') return -1;
    line += 5;
    char *end = strpbrk(line, "\r\n");
    if (end) *end = '\0';
    if (*line != '/') return -1;

    char *dec = url_decode(line);
    if (!dec) return -1;
    snprintf(out, n, "%s", dec);
    free(dec);
    return strchr(out, '/') == out ? 0 : -1;
}

/* Move a trashed item back to the location recorded in its .trashinfo.  Uses
 * the same child/progress pipe as trash, including cross-device copies. */
static int restore_path_ex(const char *path, XferCtx *c,
                           long long item_count, long long item_bytes)
{
    char orig[PATH_MAX], dir[PATH_MAX], dest[PATH_MAX];
    if (trash_original_path(path, orig, sizeof orig) != 0) return -1;
    path_dirname(orig, dir, sizeof dir);
    if (trash_mkdir_p(dir) != 0) return -1;
    if (path_unique(dir, orig, dest, sizeof dest, 0) != 0) return -1;

    if (rename(path, dest) != 0) {
        if (errno != EXDEV) return -1;
        if (xfer_copy_tree(path, dest, c) != 0) {
            trash_remove_tree(dest);
            return -1;
        }
        if (trash_remove_tree(path) != 0) {
            trash_remove_tree(dest);
            return -1;
        }
    } else {
        c->items += item_count;
        c->bytes += item_bytes;
        xfer_sendf(c->fd, "P %lld %lld", c->items, c->bytes);
    }

    char files[PATH_MAX], info[PATH_MAX], meta[PATH_MAX];
    if (trash_dirs(files, sizeof files, info, sizeof info) == 0) {
        snprintf(meta, sizeof meta, "%s/%s.trashinfo", info, base_name(path));
        unlink(meta);
    }
    return 0;
}

/* --fs-child request: u32 op (XOP_TRASH/XOP_DELETE/XOP_RESTORE), u32 count, then
 * length-framed source paths. Progress/result lines match --xfer-child. */
static void fs_child(int fd, int op, char (*paths)[PATH_MAX], int n)
{
    long long counts[64] = { 0 }, sizes[64] = { 0 };
    long long total_items = 0, total_bytes = 0;
    for (int i = 0; i < n; i++) {
        xfer_scan(paths[i], &counts[i], &sizes[i]);
        total_items += counts[i];
        total_bytes += sizes[i];
    }
    xfer_sendf(fd, "T %lld %lld", total_items, total_bytes);

    XferCtx ctx = { .fd = fd };
    int done = 0, failed = 0;
    for (int i = 0; i < n; i++) {
        char name[NAME_MAX + 1];
        xfer_name(name, sizeof name, base_name(paths[i]));
        xfer_sendf(fd, "N %s", name);
        int ok = op == XOP_TRASH
            ? trash_path_ex(paths[i], &ctx, counts[i], sizes[i]) == 0
            : op == XOP_RESTORE
            ? restore_path_ex(paths[i], &ctx, counts[i], sizes[i]) == 0
            : xfer_delete_tree(paths[i], &ctx) == 0;
        if (ok) done++;
        else failed++;
    }
    xfer_sendf(fd, "D %d %d", done, failed);
    _exit(failed ? 1 : 0);
}

static void path_dirname(const char *path, char *out, size_t n)
{
    const char *slash = strrchr(path, '/');
    if (!slash) {
        snprintf(out, n, ".");
    } else if (slash == path) {
        snprintf(out, n, "/");
    } else {
        size_t len = (size_t)(slash - path);
        if (len >= n) len = n - 1;
        memcpy(out, path, len);
        out[len] = '\0';
    }
}

/* Fork the re-exec'd transfer child and wire the command/progress pipes. */
static pid_t xfer_spawn_child(int p[2], int q[2], const char *child_arg)
{
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        close(q[1]);
        if (dup2(q[0], STDIN_FILENO) < 0) _exit(127);
        if (q[0] != STDIN_FILENO) close(q[0]);
        /* Progress must go to the pipe the parent polls, not to the
         * inherited stdout. Without this the window never sees T/N/B/P. */
        if (dup2(p[1], STDOUT_FILENO) < 0) _exit(127);
        if (p[1] != STDOUT_FILENO) close(p[1]);
        char *av[] = { (char *)"/proc/self/exe", (char *)child_arg, NULL };
        execv(av[0], av);
        _exit(127);
    }
    close(p[1]);
    close(q[0]);
    return pid;
}

static void do_paste(App *a, const char *dest_dir)
{
    if (a->n_clip <= 0) { status_set(a, "Clipboard is empty"); return; }
    if (a->xfer.active) {
        status_set(a, "Another transfer is already running");
        return;
    }
    /* An internal drop can target a different folder without changing cwd. */
    const char *dir = dest_dir && *dest_dir ? dest_dir : a->cwd;

    int n = a->n_clip;
    if (n > 64) n = 64;
    char (*srcs)[PATH_MAX] = calloc((size_t)n, sizeof *srcs);
    char (*dsts)[PATH_MAX] = calloc((size_t)n, sizeof *dsts);
    if (!srcs || !dsts) {
        free(srcs); free(dsts);
        status_set(a, "Not enough memory to start transfer");
        return;
    }
    int bad = 0;
    for (int i = 0; i < n; i++) {
        snprintf(srcs[i], PATH_MAX, "%s", a->clipboard[i]);
        if (path_unique(dir, srcs[i], dsts[i], PATH_MAX,
                        !a->clip_cut) != 0)
            bad++;
    }
    if (bad) {
        free(srcs); free(dsts);
        status_set(a, "Cannot choose a destination name");
        return;
    }

    int p[2], q[2];
    if (pipe2(p, O_CLOEXEC) < 0) {
        free(srcs); free(dsts);
        status_set(a, "pipe failed: %s", strerror(errno));
        return;
    }
    if (pipe2(q, O_CLOEXEC) < 0) {
        close(p[0]); close(p[1]);
        free(srcs); free(dsts);
        status_set(a, "pipe failed: %s", strerror(errno));
        return;
    }
    int flags = fcntl(p[0], F_GETFL, 0);
    if (flags >= 0) fcntl(p[0], F_SETFL, flags | O_NONBLOCK);

    int cut = a->clip_cut;
    char src_dir[PATH_MAX], dst_dir[PATH_MAX];
    path_dirname(srcs[0], src_dir, sizeof src_dir);
    path_dirname(dsts[0], dst_dir, sizeof dst_dir);
    post_xfer_arm(a, dst_dir, dsts, n);
    pid_t pid = xfer_spawn_child(p, q, "--xfer-child");
    if (pid < 0) {
        post_xfer_disarm(a);
        close(q[1]);
        close(p[0]);
        free(srcs);
        free(dsts);
        status_set(a, "fork failed: %s", strerror(errno));
        return;
    }
    int sent = xfer_write_u32(q[1], (uint32_t)cut) &&
               xfer_write_u32(q[1], (uint32_t)n);
    for (int i = 0; sent && i < n; i++) {
        uint32_t sl = (uint32_t)strlen(srcs[i]) + 1;
        uint32_t dl = (uint32_t)strlen(dsts[i]) + 1;
        sent = xfer_write_u32(q[1], sl) &&
               xfer_write_all(q[1], srcs[i], sl) &&
               xfer_write_u32(q[1], dl) &&
               xfer_write_all(q[1], dsts[i], dl);
    }
    close(q[1]);
    free(srcs);
    free(dsts);
    if (!sent) {
        post_xfer_disarm(a);
        close(p[0]);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        status_set(a, "Cannot start transfer");
        return;
    }

    Transfer *x = &a->xfer;
    memset(x, 0, sizeof *x);
    x->pid = pid;
    x->fd = p[0];
    x->app = a;
    x->active = 1;
    x->cut = cut;
    x->op = cut ? XOP_MOVE : XOP_COPY;
    snprintf(x->src_dir, sizeof x->src_dir, "%s", src_dir);
    snprintf(x->dst_dir, sizeof x->dst_dir, "%s", dst_dir);
    x->w = 520;
    x->h = 220;
    snprintf(x->current, sizeof x->current, "Scanning...");
    xfer_window_schedule(a);
    status_set(a, "%s %d item%s", cut ? "Moving" : "Copying", n,
               n == 1 ? "" : "s");
    a->dirty = 1;
}

/* Start a trash or permanent-delete operation in a re-exec'd child. It uses
 * the exact same pipe/progress window as copy/paste, so the UI stays live. */
static void fs_op_start(App *a, int op, char (*paths)[PATH_MAX], int n)
{
    if (n <= 0) return;
    if (a->xfer.active) {
        status_set(a, "Another operation is already running");
        return;
    }

    int p[2] = { -1, -1 }, q[2] = { -1, -1 };
    if (pipe2(p, O_CLOEXEC) < 0 || pipe2(q, O_CLOEXEC) < 0) {
        for (int i = 0; i < 2; i++) {
            if (p[i] >= 0) close(p[i]);
            if (q[i] >= 0) close(q[i]);
        }
        status_set(a, "pipe failed: %s", strerror(errno));
        return;
    }
    int flags = fcntl(p[0], F_GETFL, 0);
    if (flags >= 0) fcntl(p[0], F_SETFL, flags | O_NONBLOCK);

    pid_t pid = xfer_spawn_child(p, q, "--fs-child");
    if (pid < 0) {
        close(q[1]);
        close(p[0]);
        status_set(a, "fork failed: %s", strerror(errno));
        return;
    }

    int sent = xfer_write_u32(q[1], (uint32_t)op) &&
               xfer_write_u32(q[1], (uint32_t)n);
    for (int i = 0; sent && i < n; i++) {
        uint32_t len = (uint32_t)strlen(paths[i]) + 1;
        sent = xfer_write_u32(q[1], len) && xfer_write_all(q[1], paths[i], len);
    }
    close(q[1]);
    if (!sent) {
        close(p[0]);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        status_set(a, "Cannot start operation");
        return;
    }

    Transfer *x = &a->xfer;
    memset(x, 0, sizeof *x);
    x->pid = pid;
    x->fd = p[0];
    x->app = a;
    x->active = 1;
    x->op = op;
    path_dirname(paths[0], x->src_dir, sizeof x->src_dir);
    x->w = 520;
    x->h = 220;
    snprintf(x->current, sizeof x->current, "Scanning...");
    xfer_window_schedule(a);
    status_set(a, "%s %d item%s", op == XOP_TRASH ? "Moving to Trash" :
               op == XOP_RESTORE ? "Restoring" : "Permanently deleting", n,
               n == 1 ? "" : "s");
    a->dirty = 1;
}

static char g_delete_paths[64][PATH_MAX];
static int g_delete_n;
static char g_compress_paths[64][PATH_MAX];
static int g_compress_n;
static int g_compress_fmt; /* 0=targz 1=tar 2=zip */

static void dialog_clear(App *a)
{
    if (!a->dialog.type && !a->dlg.surface) return;
    if (a->dialog.type == 6) g_compress_n = 0;
    dialog_window_close(a);
    memset(&a->dialog, 0, sizeof a->dialog);
    g_delete_n = 0;
    a->dirty = 1;
}

static void fs_op_selected(App *a, int op)
{
    int idx[512];
    int n = selected_indices(a, idx, 512);
    if (n == 0) return;
    if (n > 64) n = 64;
    char (*paths)[PATH_MAX] = calloc((size_t)n, sizeof *paths);
    if (!paths) { status_set(a, "Not enough memory"); return; }
    for (int i = 0; i < n; i++)
        snprintf(paths[i], PATH_MAX, "%s", a->ents[idx[i]].path);
    fs_op_start(a, op, paths, n);
    free(paths);
}

static void do_delete(App *a)
{
    fs_op_selected(a, XOP_TRASH);
}

static void do_restore(App *a)
{
    fs_op_selected(a, XOP_RESTORE);
}

static void do_delete_permanent(App *a)
{
    int idx[512];
    int n = selected_indices(a, idx, 512);
    if (n == 0) return;
    if (a->xfer.active) {
        status_set(a, "Another operation is already running");
        return;
    }
    g_delete_n = 0;
    for (int i = 0; i < n && g_delete_n < 64; i++)
        snprintf(g_delete_paths[g_delete_n++], PATH_MAX, "%s",
                 a->ents[idx[i]].path);

    char msg[512];
    if (g_delete_n == 1)
        snprintf(msg, sizeof msg,
                 "Permanently delete \u201c%s\u201d? This cannot be undone.",
                 base_name(g_delete_paths[0]));
    else
        snprintf(msg, sizeof msg,
                 "Permanently delete %d items? This cannot be undone.",
                 g_delete_n);
    dialog_open(a, 4, "Delete Permanently", msg, NULL);
}

static void dialog_open(App *a, int type, const char *title,
                        const char *text, const char *path)
{
    if (type == 5) {
        /* Drop any earlier toplevel dialog before switching to the in-surface
         * chooser, so the old window cannot stay mapped with stale content. */
        dialog_window_close(a);
    }
    memset(&a->dialog, 0, sizeof a->dialog);
    if (type != 4) g_delete_n = 0;
    if (type != 6) { g_compress_n = 0; g_compress_fmt = 0; }
    a->dialog.type = type;
    snprintf(a->dialog.title, sizeof a->dialog.title, "%s", title);
    snprintf(a->dialog.text, sizeof a->dialog.text, "%s", text ? text : "");
    if (path) snprintf(a->dialog.path, sizeof a->dialog.path, "%s", path);
    a->dialog.cursor = (int)strlen(a->dialog.text);
    caret_reset(a);
    a->dirty = 1;
    if (type == 5) {
        /* No new surface means no focus handoff to wait for. */
        a->pointer_menu = NULL;
        a->pointer_target = a->pointer_surface == a->surface ? 1 : 0;
    } else {
        dialog_window_open(a);
    }
}

static void do_rename(App *a, const char *path)
{
    char title[128];
    snprintf(title, sizeof title, "Rename %s", base_name(path));
    dialog_open(a, 1, title, base_name(path), path);
}

/* Dialog content lives on its own toplevel surface. A key press or click that
 * changes the text, caret, or choice must dirty that surface too; marking only
 * App.dirty repaints the main window and leaves the dialog showing its old
 * buffer, which looks like the panel ignored the input. */
static void dialog_content_changed(App *a)
{
    a->dirty = 1;
    a->dlg.dirty = 1;
}

static void str_trim_inplace(char *s)
{
    if (!s) return;
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\n' || s[n - 1] == '\r'))
        s[--n] = '\0';
}

static void do_compress(App *a, char paths[][PATH_MAX], int n, int fmt, const char *name_override);

static void dialog_commit(App *a)
{
    Dialog *d = &a->dialog;
    int reload = d->type == 1 || d->type == 2;
    if (d->type == 1 || d->type == 6) str_trim_inplace(d->text);
    if (d->type == 4) {
        if (g_delete_n > 0)
            fs_op_start(a, XOP_DELETE, g_delete_paths, g_delete_n);
        g_delete_n = 0;
    } else if (d->type == 6) {
        if (g_compress_n > 0 && d->text[0]) {
            do_compress(a, g_compress_paths, g_compress_n, g_compress_fmt, d->text);
            reload = 1;
        }
        g_compress_n = 0;
    } else if (d->type == 5) {
        if (d->selected >= 0 && d->selected < d->nchoices) {
            int index = d->choices[d->selected];
            if (index >= 0 && index < a->n_apps) {
                if (default_app_set(a, d->text, a->apps[index].id))
                    status_set(a, "Default app for %s: %s", d->text,
                               a->apps[index].name);
                else
                    status_set(a, "Could not save default app for %s",
                               d->text);
                if (d->launch_after && d->path[0])
                    launch_app(a, index, d->path);
            }
        }
    } else if (d->type == 1 && d->path[0] && d->text[0]) {
        char parent[PATH_MAX], dst[PATH_MAX];
        snprintf(parent, sizeof parent, "%s", d->path);
        char *slash = strrchr(parent, '/');
        if (slash) *slash = '\0'; else snprintf(parent, sizeof parent, ".");
        path_join(dst, sizeof dst, parent, d->text);
        if (rename(d->path, dst) != 0)
            status_set(a, "Cannot rename: %s", strerror(errno));
        else status_set(a, "Renamed to %s", d->text);
    } else if (d->type == 2 && d->text[0]) {
        char p[PATH_MAX];
        path_join(p, sizeof p, a->cwd, d->text);
        FILE *f = fopen(p, "w");
        if (f) { fclose(f); status_set(a, "Created %s", d->text); }
        else status_set(a, "Cannot create %s: %s", d->text, strerror(errno));
    }
    dialog_clear(a);
    if (reload) dir_load(a, a->cwd);
    a->dirty = 1;
}

/* ------------------------------------------------------------------ */
/*  Archive support (tar/tar.gz/zip create+extract, rar extract)       */
/* ------------------------------------------------------------------ */

static int g_archive_progress_fd = -1;
static long long g_arch_items = 0;
static long long g_arch_bytes = 0;

static void archive_progress_emit(const char *line)
{
    if (g_archive_progress_fd < 0 || !line) return;
    size_t len = strlen(line);
    (void)write(g_archive_progress_fd, line, len);
}

static void archive_progress_item(const char *name)
{
    char buf[PATH_MAX + 8];
    snprintf(buf, sizeof buf, "N %s\n", name ? name : "");
    archive_progress_emit(buf);
}

static void archive_progress_count(long long items, long long bytes)
{
    char buf[96];
    snprintf(buf, sizeof buf, "P %lld %lld\n", items, bytes);
    archive_progress_emit(buf);
}

static void archive_progress_done(int done, int failed)
{
    char buf[64];
    snprintf(buf, sizeof buf, "D %d %d\n", done, failed);
    archive_progress_emit(buf);
}

static int archive_is_supported_name(const char *name)
{
    if (!name) return 0;
    const char *e = strrchr(name, '.');
    if (!e || e == name) return 0;
    char ext[16];
    snprintf(ext, sizeof ext, "%s", e + 1);
    for (char *p = ext; *p; p++) *p = (char)tolower((unsigned char)*p);
    if (!strcmp(ext, "zip") || !strcmp(ext, "rar") || !strcmp(ext, "7z") ||
        !strcmp(ext, "tar") || !strcmp(ext, "gz") || !strcmp(ext, "tgz") ||
        !strcmp(ext, "bz2") || !strcmp(ext, "xz") || !strcmp(ext, "tbz2") ||
        !strcmp(ext, "txz"))
        return 1;
    /* handle .tar.gz / .tar.bz2 / .tar.xz */
    size_t len = strlen(name);
    if (len > 7) {
        const char *tail = name + len - 7;
        if (!strcasecmp(tail, ".tar.gz") || !strcasecmp(tail, ".tar.xz")) return 1;
    }
    if (len > 8) {
        const char *tail = name + len - 8;
        if (!strcasecmp(tail, ".tar.bz2")) return 1;
    }
    return 0;
}

static void archive_base_name(const char *name, char *out, size_t n)
{
    snprintf(out, n, "%s", name ? name : "archive");
    /* strip known compound suffixes first */
    size_t len = strlen(out);
    const char *comp[] = { ".tar.gz", ".tar.bz2", ".tar.xz", ".tbz2", ".tgz", ".txz", NULL };
    for (int i = 0; comp[i]; i++) {
        size_t sl = strlen(comp[i]);
        if (len > sl && !strcasecmp(out + len - sl, comp[i])) {
            out[len - sl] = '\0';
            return;
        }
    }
    char *dot = strrchr(out, '.');
    if (dot && dot != out) {
        const char *ext = dot + 1;
        if (!strcasecmp(ext, "zip") || !strcasecmp(ext, "rar") || !strcasecmp(ext, "7z") ||
            !strcasecmp(ext, "tar") || !strcasecmp(ext, "gz") || !strcasecmp(ext, "bz2") ||
            !strcasecmp(ext, "xz"))
            *dot = '\0';
    }
}

static int archive_mkdirs(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    size_t len = strlen(tmp);
    if (!len) return -1;
    if (tmp[len - 1] == '/') tmp[len - 1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int archive_copy_data(struct archive *ar, struct archive *aw)
{
    for (;;) {
        const void *buff;
        size_t size;
        la_int64_t offset;
        int r = archive_read_data_block(ar, &buff, &size, &offset);
        if (r == ARCHIVE_EOF) return ARCHIVE_OK;
        if (r < ARCHIVE_OK) return r;
        r = (int)archive_write_data_block(aw, buff, size, offset);
        if (r < ARCHIVE_OK) return r;
    }
}

static int archive_extract(const char *archive_path, char *out_dir, size_t out_dir_n,
                           char *err, size_t errn)
{
    err[0] = '\0';
    out_dir[0] = '\0';
    if (!archive_path) {
        snprintf(err, errn, "Missing archive path");
        return -1;
    }
    char parent[PATH_MAX];
    snprintf(parent, sizeof parent, "%s", archive_path);
    char *slash = strrchr(parent, '/');
    if (slash) *slash = '\0'; else snprintf(parent, sizeof parent, ".");

    char base[NAME_MAX + 1];
    archive_base_name(base_name(archive_path), base, sizeof base);
    if (!base[0]) snprintf(base, sizeof base, "extracted");

    char dest[PATH_MAX];
    snprintf(dest, sizeof dest, "%s/%s", parent, base);
    struct stat st;
    if (stat(dest, &st) == 0) {
        for (int i = 2; i < 10000; i++) {
            snprintf(dest, sizeof dest, "%s/%s (%d)", parent, base, i);
            if (stat(dest, &st) != 0) break;
        }
    }
    if (mkdir(dest, 0755) != 0) {
        snprintf(err, errn, "Cannot create folder: %s", strerror(errno));
        return -1;
    }

    struct archive *a = archive_read_new();
    struct archive *ext = archive_write_disk_new();
    archive_read_support_format_all(a);
    archive_read_support_filter_all(a);
    archive_write_disk_set_options(ext,
        ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_PERM | ARCHIVE_EXTRACT_ACL |
        ARCHIVE_EXTRACT_FFLAGS);
    archive_write_disk_set_standard_lookup(ext);

    int r = archive_read_open_filename(a, archive_path, 10240);
    if (r != ARCHIVE_OK) {
        snprintf(err, errn, "%s", archive_error_string(a));
        archive_read_free(a);
        archive_write_free(ext);
        return -1;
    }

    struct archive_entry *entry;
    int ok = 0;
    long long items = 0, bytes = 0;
    while ((r = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
        const char *cur = archive_entry_pathname(entry);
        if (!cur || !*cur) { archive_read_data_skip(a); continue; }
        /* sanitize: skip absolute paths and .. components */
        if (cur[0] == '/') { archive_read_data_skip(a); continue; }
        {
            const char *p = cur;
            int bad = 0;
            while (*p) {
                if (p[0] == '.' && p[1] == '.' && (p[2] == '/' || p[2] == '\0')) { bad = 1; break; }
                while (*p && *p != '/') p++;
                while (*p == '/') p++;
            }
            if (bad) { archive_read_data_skip(a); continue; }
        }
        char full[PATH_MAX];
        snprintf(full, sizeof full, "%s/%s", dest, cur);
        archive_entry_set_pathname(entry, full);

        archive_progress_item(cur);

        /* ensure parent dir exists */
        char fullcopy[PATH_MAX];
        snprintf(fullcopy, sizeof fullcopy, "%s", full);
        char *sl = strrchr(fullcopy, '/');
        if (sl) { *sl = '\0'; archive_mkdirs(fullcopy); }

        r = archive_write_header(ext, entry);
        if (r < ARCHIVE_OK) {
            /* non-fatal warning, keep going */
        } else if (archive_entry_size(entry) > 0) {
            r = archive_copy_data(a, ext);
            if (r < ARCHIVE_OK) {
                snprintf(err, errn, "%s", archive_error_string(a));
                ok = -1;
                break;
            }
            bytes += (long long)archive_entry_size(entry);
        }
        r = archive_write_finish_entry(ext);
        if (r < ARCHIVE_OK) {
            snprintf(err, errn, "%s", archive_error_string(ext));
            ok = -1;
            break;
        }
        items++;
        g_arch_items = items;
        g_arch_bytes = bytes;
        archive_progress_count(items, bytes);
    }
    if (ok == 0 && r != ARCHIVE_EOF) {
        snprintf(err, errn, "%s", archive_error_string(a));
        ok = -1;
    }

    archive_read_close(a);
    archive_read_free(a);
    archive_write_close(ext);
    archive_write_free(ext);

    if (ok == 0) {
        snprintf(out_dir, out_dir_n, "%s", dest);
        if (g_archive_progress_fd >= 0) {
            char rbuf[PATH_MAX + 8];
            snprintf(rbuf, sizeof rbuf, "R %s\n", dest);
            archive_progress_emit(rbuf);
        }
    }
    return ok;
}

static int archive_add_file(struct archive *a, const char *disk_path,
                            const char *entry_name, char *err, size_t errn)
{
    struct stat st;
    if (lstat(disk_path, &st) != 0) {
        snprintf(err, errn, "Cannot stat %s: %s", disk_path, strerror(errno));
        return -1;
    }

    struct archive_entry *entry = archive_entry_new();
    archive_entry_set_pathname(entry, entry_name);
    archive_entry_copy_stat(entry, &st);

    if (S_ISLNK(st.st_mode)) {
        char target[PATH_MAX];
        ssize_t n = readlink(disk_path, target, sizeof target - 1);
        if (n >= 0) { target[n] = '\0'; archive_entry_set_symlink(entry, target); }
    }

    archive_progress_item(entry_name);

    if (archive_write_header(a, entry) < ARCHIVE_OK) {
        snprintf(err, errn, "%s", archive_error_string(a));
        archive_entry_free(entry);
        return -1;
    }

    if (S_ISREG(st.st_mode)) {
        int fd = open(disk_path, O_RDONLY);
        if (fd >= 0) {
            char buf[65536];
            ssize_t nread;
            while ((nread = read(fd, buf, sizeof buf)) > 0) {
                if (archive_write_data(a, buf, (size_t)nread) < 0) {
                    snprintf(err, errn, "%s", archive_error_string(a));
                    close(fd);
                    archive_entry_free(entry);
                    return -1;
                }
                g_arch_bytes += nread;
                archive_progress_count(g_arch_items, g_arch_bytes);
            }
            close(fd);
        }
    }

    g_arch_items++;
    archive_progress_count(g_arch_items, g_arch_bytes);

    archive_entry_free(entry);
    return archive_write_finish_entry(a) < ARCHIVE_OK ? -1 : 0;
}

static int archive_add_path_recursive(struct archive *a, const char *disk_path,
                                      const char *entry_name, char *err, size_t errn)
{
    struct stat st;
    if (lstat(disk_path, &st) != 0) {
        snprintf(err, errn, "Cannot stat %s: %s", disk_path, strerror(errno));
        return -1;
    }
    if (archive_add_file(a, disk_path, entry_name, err, errn) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return 0;

    DIR *d = opendir(disk_path);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char child_disk[PATH_MAX], child_entry[PATH_MAX];
        path_join(child_disk, sizeof child_disk, disk_path, de->d_name);
        snprintf(child_entry, sizeof child_entry, "%s/%s", entry_name, de->d_name);
        if (archive_add_path_recursive(a, child_disk, child_entry, err, errn) != 0) {
            closedir(d);
            return -1;
        }
    }
    closedir(d);
    return 0;
}

/* fmt: 0 = tar.gz, 1 = tar, 2 = zip */
static int archive_create(const char *out_path, char inputs[][PATH_MAX], int n_inputs,
                          int fmt, char *err, size_t errn)
{
    err[0] = '\0';
    g_arch_items = 0;
    g_arch_bytes = 0;
    struct archive *a = archive_write_new();
    if (fmt == 2) {
        archive_write_set_format_zip(a);
    } else {
        archive_write_set_format_pax_restricted(a);
        if (fmt == 0) archive_write_add_filter_gzip(a);
    }
    if (archive_write_open_filename(a, out_path) != ARCHIVE_OK) {
        snprintf(err, errn, "%s", archive_error_string(a));
        archive_write_free(a);
        return -1;
    }
    for (int i = 0; i < n_inputs; i++) {
        const char *base = base_name(inputs[i]);
        if (archive_add_path_recursive(a, inputs[i], base, err, errn) != 0) {
            archive_write_close(a);
            archive_write_free(a);
            unlink(out_path);
            return -1;
        }
    }
    archive_write_close(a);
    archive_write_free(a);
    return 0;
}

static int archive_op_start(App *a, int op, const char *archive_path,
                            char inputs[][PATH_MAX], int n_inputs,
                            int fmt, const char *out_path)
{
    if (a->xfer.active) {
        status_set(a, "Another operation is already running");
        return -1;
    }
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) < 0) {
        status_set(a, "pipe failed: %s", strerror(errno));
        return -1;
    }
    int flags = fcntl(pfd[0], F_GETFL, 0);
    if (flags >= 0) fcntl(pfd[0], F_SETFL, flags | O_NONBLOCK);

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]); close(pfd[1]);
        status_set(a, "fork failed: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        g_archive_progress_fd = pfd[1];
        char err[512] = {0};
        int rc = 0;
        if (op == XOP_EXTRACT) {
            char out[PATH_MAX] = {0};
            g_arch_items = 0; g_arch_bytes = 0;
            rc = archive_extract(archive_path, out, sizeof out, err, sizeof err);
            if (rc == 0) archive_progress_done((int)g_arch_items > 0 ? (int)g_arch_items : 1, 0);
            else archive_progress_done((int)g_arch_items, 1);
        } else {
            rc = archive_create(out_path, inputs, n_inputs, fmt, err, sizeof err);
            if (rc == 0) {
                if (out_path && *out_path) {
                    char rbuf[PATH_MAX + 8];
                    snprintf(rbuf, sizeof rbuf, "R %s\n", out_path);
                    archive_progress_emit(rbuf);
                }
                archive_progress_done((int)g_arch_items > 0 ? (int)g_arch_items : n_inputs, 0);
            } else archive_progress_done((int)g_arch_items, 1);
        }
        close(pfd[1]);
        _exit(rc == 0 ? 0 : 1);
    }
    close(pfd[1]);

    Transfer *x = &a->xfer;
    memset(x, 0, sizeof *x);
    x->pid = pid;
    x->fd = pfd[0];
    x->app = a;
    x->active = 1;
    x->op = op;
    x->internal = 1;
    snprintf(x->dst_dir, sizeof x->dst_dir, "%s", a->cwd);
    if (op == XOP_EXTRACT && archive_path)
        snprintf(x->src_dir, sizeof x->src_dir, "%s", archive_path);
    x->w = 520;
    x->h = 220;
    snprintf(x->current, sizeof x->current, "Scanning...");
    xfer_window_schedule(a);
    status_set(a, "%s...", op == XOP_EXTRACT ? "Extracting" : "Compressing");
    a->dirty = 1;
    return 0;
}

static void do_extract(App *a, const char *path)
{
    archive_op_start(a, XOP_EXTRACT, path, NULL, 0, 0, NULL);
}

static void do_compress(App *a, char paths[][PATH_MAX], int n, int fmt, const char *name_override)
{
    if (n <= 0) return;
    const char *ext = (fmt == 2) ? ".zip" : (fmt == 1) ? ".tar" : ".tar.gz";
    char name[NAME_MAX + 64];
    if (name_override && name_override[0]) {
        snprintf(name, sizeof name, "%s", name_override);
        size_t ln = strlen(name);
        size_t le = strlen(ext);
        if (!(fmt == 0 && ln > 7 && !strcasecmp(name + ln - 7, ".tar.gz")) &&
            !(fmt == 1 && ln > 4 && !strcasecmp(name + ln - 4, ".tar")) &&
            !(fmt == 2 && ln > 4 && !strcasecmp(name + ln - 4, ".zip")))
            if (ln < le || strcasecmp(name + ln - le, ext) != 0)
                strncat(name, ext, sizeof name - strlen(name) - 1);
    } else {
        snprintf(name, sizeof name, "%s%s", base_name(paths[0]), ext);
    }

    char out[PATH_MAX];
    path_join(out, sizeof out, a->cwd, name);
    struct stat st;
    if (stat(out, &st) == 0) {
        char stem[NAME_MAX + 64];
        snprintf(stem, sizeof stem, "%s", name);
        if (fmt == 0 && strlen(stem) > 7) {
            char *p = stem + strlen(stem) - 7;
            if (!strcasecmp(p, ".tar.gz")) *p = '\0';
        } else {
            char *dot = strrchr(stem, '.');
            if (dot) *dot = '\0';
        }
        for (int i = 2; i < 10000; i++) {
            char candidate[NAME_MAX + 64];
            snprintf(candidate, sizeof candidate, "%s (%d)%s", stem, i, ext);
            path_join(out, sizeof out, a->cwd, candidate);
            if (stat(out, &st) != 0) { snprintf(name, sizeof name, "%s", candidate); break; }
        }
    }
    archive_op_start(a, XOP_COMPRESS, NULL, paths, n, fmt, out);
}

static void do_new_item(App *a, int kind)
{
    const char *name = kind == A_NEW_FOLDER ? "New folder" :
                       kind == A_NEW_ZIP ? "New zip folder.zip" :
                       "New Text Document.txt";
    char p[PATH_MAX];
    path_join(p, sizeof p, a->cwd, name);
    if (kind == A_NEW_FOLDER || kind == A_NEW_ZIP) {
        if (mkdir(p, 0755) != 0) { status_set(a, "Cannot create folder: %s", strerror(errno)); return; }
        dir_load(a, a->cwd);
        do_rename(a, p);
    } else {
        FILE *f = fopen(p, "w");
        if (!f) { status_set(a, "Cannot create file: %s", strerror(errno)); return; }
        fclose(f);
        dir_load(a, a->cwd);
        do_rename(a, p);
    }
}

static void do_shortcut(App *a, const char *path)
{
    char name[PATH_MAX], desktop[PATH_MAX];
    snprintf(name, sizeof name, "Shortcut to %s.desktop", base_name(path));
    path_join(desktop, sizeof desktop, a->cwd, name);
    const char *icon = "text-x-generic";
    for (int i = 0; i < a->n_ents; i++)
        if (!strcmp(a->ents[i].path, path)) { icon = a->ents[i].icon; break; }
    FILE *f = fopen(desktop, "w");
    if (!f) { status_set(a, "Cannot create shortcut: %s", strerror(errno)); return; }
    fprintf(f, "[Desktop Entry]\nType=Application\nName=%s\nIcon=%s\n"
               "Exec=gio open \"%s\"\nTerminal=false\n",
            base_name(path), icon, path);
    fclose(f);
    status_set(a, "Created %s", name);
    dir_load(a, a->cwd);
}

static void toggle_favorite(App *a, const char *path, int add)
{
    if (add) {
        for (int i = 0; i < a->n_favorites; i++)
            if (!strcmp(a->favorites[i], path)) return;
        if (a->n_favorites < 24) {
            snprintf(a->favorites[a->n_favorites++], PATH_MAX, "%s", path);
            status_set(a, "Pinned to Quick access");
        }
    } else {
        for (int i = 0; i < a->n_favorites; i++) {
            if (!strcmp(a->favorites[i], path)) {
                for (int k = i + 1; k < a->n_favorites; k++)
                    snprintf(a->favorites[k - 1], PATH_MAX, "%s", a->favorites[k]);
                a->n_favorites--;
                status_set(a, "Removed from Quick access");
                return;
            }
        }
    }
}

static int is_favorite(App *a, const char *path)
{
    for (int i = 0; i < a->n_favorites; i++)
        if (!strcmp(a->favorites[i], path)) return 1;
    return 0;
}

/* ---- Open with: GIO-backed MIME and default application handling ----- */

/* Ask GIO (shared-mime-info globs + magic + aliases), exactly like Nemo.
 * The extension/magic fallback is only used when GIO cannot inspect the
 * path at all; it is deliberately small. */
static const char *mime_for(const char *name)
{
    static char mime[128];
    mime[0] = '\0';
    if (name && *name) {
        GFile *file = g_file_new_for_path(name);
        GError *err = NULL;
        GFileInfo *info = g_file_query_info(file,
            G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE, G_FILE_QUERY_INFO_NONE,
            NULL, &err);
        if (info) {
            const char *ct = g_file_info_get_content_type(info);
            if (ct && *ct) snprintf(mime, sizeof mime, "%s", ct);
            g_object_unref(info);
        }
        if (err) g_clear_error(&err);
        g_object_unref(file);
    }
    if (!mime[0]) {
        const char *dot = name ? strrchr(name, '.') : NULL;
        if (dot) {
            const char *e = dot + 1;
            static const struct { const char *ext, *mime; } m[] = {
                { "png", "image/png" }, { "jpg", "image/jpeg" },
                { "jpeg", "image/jpeg" }, { "gif", "image/gif" },
                { "webp", "image/webp" }, { "svg", "image/svg+xml" },
                { "mp4", "video/mp4" }, { "mkv", "video/x-matroska" },
                { "webm", "video/webm" }, { "mp3", "audio/mpeg" },
                { "flac", "audio/flac" }, { "wav", "audio/x-wav" },
                { "pdf", "application/pdf" }, { "txt", "text/plain" },
                { "md", "text/plain" }, { "html", "text/html" },
                { "zip", "application/zip" },
                { "xopp", "application/x-xopp" }, { "xoj", "application/x-xoj" },
                { "xojpp", "application/x-xojpp" }, { "xopt", "application/x-xopt" },
            };
            for (size_t i = 0; i < sizeof m / sizeof m[0]; i++)
                if (!strcasecmp(e, m[i].ext)) {
                    snprintf(mime, sizeof mime, "%s", m[i].mime);
                    break;
                }
        }
        if (!mime[0] && name && *name) {
            unsigned char head[8] = { 0 };
            int fd = open(name, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                ssize_t n = read(fd, head, sizeof head);
                close(fd);
                if (n >= 5 && !memcmp(head, "%PDF-", 5))
                    snprintf(mime, sizeof mime, "application/pdf");
                else if (n >= 8 && !memcmp(head, "\211PNG\r\n\032\n", 8))
                    snprintf(mime, sizeof mime, "image/png");
                else if (n >= 3 && head[0] == 0xff && head[1] == 0xd8 &&
                         head[2] == 0xff)
                    snprintf(mime, sizeof mime, "image/jpeg");
            }
        }
        if (!mime[0]) snprintf(mime, sizeof mime, "application/octet-stream");
    }
    return mime;
}

/* GIO owns the XDG application list: it honours XDG_DATA_DIRS, localised
 * names, Hidden/TryExec, and user overrides by desktop id.  NoDisplay apps
 * are intentionally kept here: GIO and Nemo include them in Open with. */
static void apps_load(App *a)
{
    a->n_apps = 0;
    GList *list = g_app_info_get_all();
    int max = A_APP_MAX - A_APP_BASE;
    for (GList *it = list; it && a->n_apps < max; it = it->next) {
        GAppInfo *info = it->data;
        const char *id = g_app_info_get_id(info);
        const char *name = g_app_info_get_name(info);
        const char *exec = g_app_info_get_executable(info);
        if (!id || !*id || !name || !*name || !exec || !*exec) continue;
        const char *icon = "", *mime = "";
        if (G_IS_DESKTOP_APP_INFO(info)) {
            GDesktopAppInfo *desktop = G_DESKTOP_APP_INFO(info);
            const char *v = g_desktop_app_info_get_string(desktop, "Icon");
            if (v) icon = v;
            v = g_desktop_app_info_get_string(desktop, "MimeType");
            if (v) mime = v;
        }
        AppEnt *ap = &a->apps[a->n_apps++];
        memset(ap, 0, sizeof *ap);
        snprintf(ap->name, sizeof ap->name, "%s", name);
        snprintf(ap->exec, sizeof ap->exec, "%s", exec);
        snprintf(ap->icon, sizeof ap->icon, "%s", icon);
        snprintf(ap->id, sizeof ap->id, "%s", id);
        snprintf(ap->mime, sizeof ap->mime, "%s", mime);
    }
    g_list_free_full(list, g_object_unref);
}

/* GIO handles Exec field codes, quoting, Terminal=true, DBusActivatable and
 * launch errors, so we never interpret Exec= ourselves. */
static void launch_app(App *a, int index, const char *path)
{
    if (index < 0 || index >= a->n_apps) return;
    AppEnt *ap = &a->apps[index];
    GDesktopAppInfo *info = g_desktop_app_info_new(ap->id);
    if (!info) {
        status_set(a, "Cannot open with %s: application is unavailable",
                   ap->name);
        return;
    }
    GError *err = NULL;
    GFile *file = path && *path ? g_file_new_for_path(path) : NULL;
    GList *files = file ? g_list_append(NULL, file) : NULL;
    gboolean ok = g_app_info_launch(G_APP_INFO(info), files, NULL, &err);
    if (file) {
        g_object_unref(file);
        g_list_free(files);
    }
    g_object_unref(info);
    if (!ok) {
        if (err) {
            status_set(a, "Cannot open with %s: %s", ap->name, err->message);
            g_clear_error(&err);
        } else {
            status_set(a, "Cannot open with %s", ap->name);
        }
        return;
    }
    status_set(a, "Opening with %s", ap->name);
}

static int find_app_by_id(App *a, const char *id)
{
    if (!id || !id[0]) return -1;
    for (int i = 0; i < a->n_apps; i++)
        if (!strcmp(a->apps[i].id, id)) return i;
    return -1;
}

/* Defaults live only in the user's XDG mimeapps.list, which is the same
 * store Nemo and every other GIO/GTK app use.  No private per-app list is
 * consulted, so jtfiles and jtwpi can never disagree about a default. */
static int default_app_set(App *a, const char *mime, const char *id)
{
    (void)a;
    if (!mime || !*mime || !id || !*id) return 0;
    GDesktopAppInfo *info = g_desktop_app_info_new(id);
    if (!info) return 0;
    GError *err = NULL;
    gboolean ok = g_app_info_set_as_default_for_type(G_APP_INFO(info), mime,
                                                     &err);
    if (err) g_clear_error(&err);
    g_object_unref(info);
    return ok ? 1 : 0;
}

static const char *default_app_id(App *a, const char *mime)
{
    (void)a;
    static char system[160];
    system[0] = '\0';
    if (!mime || !mime[0]) return "";
    GAppInfo *info = g_app_info_get_default_for_type(mime, FALSE);
    if (info) {
        const char *id = g_app_info_get_id(info);
        if (id && *id) snprintf(system, sizeof system, "%s", id);
        g_object_unref(info);
    }
    return system;
}

/* Add an app GIO knows about but our metadata list did not (rare). */
static int app_ensure(App *a, GAppInfo *info)
{
    const char *id = g_app_info_get_id(info);
    if (!id || !*id) return -1;
    int index = find_app_by_id(a, id);
    if (index >= 0) return index;
    if (a->n_apps >= A_APP_MAX - A_APP_BASE) return -1;
    AppEnt *ap = &a->apps[a->n_apps++];
    memset(ap, 0, sizeof *ap);
    snprintf(ap->id, sizeof ap->id, "%s", id);
    const char *v = g_app_info_get_name(info);
    if (v) snprintf(ap->name, sizeof ap->name, "%s", v);
    v = g_app_info_get_executable(info);
    if (v) snprintf(ap->exec, sizeof ap->exec, "%s", v);
    if (G_IS_DESKTOP_APP_INFO(info)) {
        GDesktopAppInfo *desktop = G_DESKTOP_APP_INFO(info);
        v = g_desktop_app_info_get_string(desktop, "Icon");
        if (v) snprintf(ap->icon, sizeof ap->icon, "%s", v);
        v = g_desktop_app_info_get_string(desktop, "MimeType");
        if (v) snprintf(ap->mime, sizeof ap->mime, "%s", v);
    }
    return a->n_apps - 1;
}

/* 4 = exact/alias declaration, 3 = "type / *" wildcard, 2 = legacy generic,
 * 1 = GIO-associated with no declared MimeType, 0 = unrelated. */
static int app_mime_rank(const AppEnt *ap, const char *mime)
{
    if (!ap || !mime || !mime[0]) return 0;
    if (!ap->mime[0]) return 1;
    char list[2048];
    snprintf(list, sizeof list, "%s", ap->mime);
    char *save = NULL;
    int best = 0;
    for (char *tok = strtok_r(list, ";", &save); tok;
         tok = strtok_r(NULL, ";", &save)) {
        while (isspace((unsigned char)*tok)) tok++;
        char *end = tok + strlen(tok);
        while (end > tok && isspace((unsigned char)end[-1])) *--end = '\0';
        if (!*tok) continue;
        size_t len = strlen(tok);
        if (!strcmp(tok, "*/*")) {
            if (best < 2) best = 2;
        } else if (len > 2 && tok[len - 2] == '/' && tok[len - 1] == '*') {
            size_t type = strcspn(mime, "/");
            if (type && !strncmp(tok, mime, type) && tok[type] == '/' &&
                tok[type + 1] == '*' && tok[type + 2] == '\0' && best < 3)
                best = 3;
        } else if (!strcasecmp(tok, mime) ||
                   g_content_type_equals(mime, tok)) {
            best = 4;
        }
    }
    return best;
}

static int choice_has(const int *v, int n, int index)
{
    for (int i = 0; i < n; i++) if (v[i] == index) return 1;
    return 0;
}

static int choice_score(const App *a, int index, const char *mime,
                        const char *def)
{
    int score = app_mime_rank(&a->apps[index], mime);
    if (def && a->apps[index].id[0] && !strcmp(a->apps[index].id, def))
        score = 5;
    return score;
}

/* Insertion sort keeps the default first, then exact matches, then the rest,
 * each bucket ordered by display name like Nemo's application_compare. */
static void choices_sort(App *a, int *v, int n, const char *mime,
                         const char *def)
{
    for (int i = 1; i < n; i++) {
        int cur = v[i], j = i;
        while (j > 0) {
            int prev = v[j - 1];
            int sc = choice_score(a, cur, mime, def);
            int sp = choice_score(a, prev, mime, def);
            int before = sc > sp || (sc == sp &&
                g_utf8_collate(a->apps[cur].name, a->apps[prev].name) < 0);
            if (!before) break;
            v[j] = prev;
            j--;
        }
        v[j] = cur;
    }
}

static int app_choices_for_mime(App *a, const char *mime, int *out, int max)
{
    if (!a->n_apps) apps_load(a);
    if (!mime || !mime[0] || max <= 0) return 0;
    int n = 0;
    const char *def = default_app_id(a, mime);
    GList *list = g_app_info_get_all_for_type(mime);
    for (GList *it = list; it && n < max; it = it->next) {
        int index = app_ensure(a, it->data);
        if (index >= 0 && !choice_has(out, n, index)) out[n++] = index;
    }
    g_list_free_full(list, g_object_unref);
    for (int i = 0; i < a->n_apps && n < max; i++) {
        /* Empty MimeType only counts when GIO associated the app above. */
        if (!a->apps[i].mime[0] ||
            app_mime_rank(&a->apps[i], mime) <= 0) continue;
        if (!choice_has(out, n, i)) out[n++] = i;
    }
    choices_sort(a, out, n, mime, def);
    return n;
}

static void choose_default_dialog(App *a, const char *path, int launch_after)
{
    if (!path || !*path) return;
    if (!a->n_apps) apps_load(a);
    const char *mime = mime_for(path);
    char title[128];
    snprintf(title, sizeof title, "Default app for %s", base_name(path));
    dialog_open(a, 5, title, mime, path);

    Dialog *d = &a->dialog;
    d->launch_after = launch_after;
    int current = find_app_by_id(a, default_app_id(a, mime));
    d->nchoices = app_choices_for_mime(a, mime, d->choices,
                                       A_APP_MAX - A_APP_BASE);
    for (int i = 0; i < d->nchoices; i++) {
        if (d->choices[i] != current) continue;
        d->selected = i;
        break;
    }
    if (d->selected < 0 && d->nchoices > 0) d->selected = 0;
    if (d->nchoices == 0)
        status_set(a, "No compatible applications found");
    a->dirty = 1;
}

/* Use GIO's system default when there is one; otherwise ask once. */
static void open_default_or_choose(App *a, const char *path)
{
    if (!path || !*path) return;
    if (!a->n_apps) apps_load(a);
    const char *mime = mime_for(path);
    const char *id = default_app_id(a, mime);
    if (id[0]) {
        int index = find_app_by_id(a, id);
        if (index >= 0) {
            launch_app(a, index, path);
            return;
        }
    }
    int choices[A_APP_MAX - A_APP_BASE];
    if (app_choices_for_mime(a, mime, choices, A_APP_MAX - A_APP_BASE) > 0) {
        choose_default_dialog(a, path, 1);
        return;
    }
    open_path(path);
}

/* ------------------------------------------------------------------ */
/*  Menus                                                              */
/* ------------------------------------------------------------------ */

#define SUB_VIEW   (-1)
#define SUB_SORT   (-2)
#define SUB_GROUP  (-3)
#define SUB_NEW    (-4)
#define SUB_OPENWITH (-5)
#define SUB_COMPRESS (-6)

static MenuItem *mitem(Menu *m, int kind, int id, const char *label,
                       const char *shortcut, int enabled)
{
    MenuItem *it = &m->items[m->n++];
    memset(it, 0, sizeof *it);
    it->kind = kind;
    it->id = id;
    snprintf(it->label, sizeof it->label, "%s", label);
    snprintf(it->shortcut, sizeof it->shortcut, "%s", shortcut ? shortcut : "");
    it->enabled = enabled;
    return it;
}

static void msep(Menu *m) { mitem(m, 1, 0, "", "", 1); }

static int menu_item_y(const Menu *m, int idx)
{
    int y = 5;
    for (int i = 0; i < idx && i < m->n; i++)
        y += m->items[i].kind == 1 ? 9 : 26;
    /* Submenus anchor to the row as currently drawn, not its scrolled-away
     * position in content space. */
    y -= m->scroll;
    if (y < 0) y = 0;
    if (y > m->h - 20) y = m->h - 20;
    return y;
}

static void menu_measure(App *a, Menu *m)
{
    const double lpad = 14.0;
    const double rpad = 14.0;
    double w = 150.0;
    for (int i = 0; i < m->n; i++) {
        MenuItem *it = &m->items[i];
        if (it->kind == 1) continue;
        double left = it->kind == 3 ? 29.0 : lpad;
        double x = left + text_width(a->measure, it->label, 13, 400, 0.0);
        if (it->icon[0]) x += 22.0;
        if (it->kind == 2)
            x += 28.0; /* gap + submenu arrow */
        else if (it->shortcut[0])
            x += 18.0 + text_width(a->measure, it->shortcut, 11, 400, 0.0);
        x += rpad;
        if (x > w) w = x;
    }

    int content = 10;
    for (int i = 0; i < m->n; i++) content += m->items[i].kind == 1 ? 9 : 26;
    m->content_h = content;

    /* Keep long menus (notably Open With with many apps) on screen. This is
     * the same idea as JTLab's app-list menu: show as many rows as fit, then
     * ease the rest into view as the wheel turns. */
    int max_h = m->max_h > 0 ? m->max_h : 640;
    if (a->WIN_H > 0) {
        int room = (int)a->WIN_H - 48;
        if (room < max_h) max_h = room;
    }
    if (max_h < 120) max_h = 120;
    m->h = content < max_h ? content : max_h;
    m->max_scroll = content - m->h;
    if (m->max_scroll < 0) m->max_scroll = 0;
    if (m->max_scroll > 0) w += 14.0;   /* room for the scrollbar gutter */
    m->w = (int)ceil(w);

    m->scroll = 0;
}

static void menu_scroll_by(Menu *m, int delta)
{
    if (!m || m->max_scroll <= 0) return;
    int next = m->scroll + delta;
    if (next < 0) next = 0;
    if (next > m->max_scroll) next = m->max_scroll;
    if (next == m->scroll) return;
    m->scroll = next;
    m->dirty = 1;   /* popup only; no need to repaint the whole main window */
}

static void menu_scroll_into_view(Menu *m, int idx)
{
    if (!m || m->max_scroll <= 0 || idx < 0 || idx >= m->n) return;
    int y0 = 5;
    for (int i = 0; i < idx; i++) y0 += m->items[i].kind == 1 ? 9 : 26;
    int y1 = y0 + (m->items[idx].kind == 1 ? 9 : 26);
    int top = m->scroll, bottom = top + m->h - 6;
    if (y0 < top + 6) menu_scroll_by(m, y0 - top - 6);
    else if (y1 > bottom) menu_scroll_by(m, y1 - bottom + 6);
}

static void popup_configure(void *data, struct xdg_popup *popup,
                            int32_t x, int32_t y, int32_t w, int32_t h)
{
    (void)popup; (void)x; (void)y; (void)w; (void)h;
    Menu *m = data;
    if (!m->configured && m->app && m->app->border_anim_enabled) {
        m->popup_anim_start = mono_sec();
        m->popup_anim_active = 1;
    }
    m->configured = 1;
    m->dirty = 1;
}

static void popup_done(void *data, struct xdg_popup *popup)
{
    (void)popup;
    Menu *m = data;
    m->done = 1;
    m->dirty = 1;
}

static const struct xdg_popup_listener popup_listener = {
    .configure = popup_configure,
    .popup_done = popup_done,
};

static void popup_surface_configure(void *data, struct xdg_surface *xs,
                                    uint32_t serial)
{
    Menu *m = data;
    xdg_surface_ack_configure(xs, serial);
    if (m) {
        m->dirty = 1;
        if (m->app) m->app->dirty = 1;
    }
}

static const struct xdg_surface_listener popup_surface_listener = {
    .configure = popup_surface_configure,
};

static Menu *menu_create(App *a, Menu *parent, uint32_t serial,
                         int x, int y, MenuItem *items, int n, int max_h)
{
    Menu *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    m->app = a;
    m->parent = parent;
    m->max_h = max_h;
    m->n = n > MENU_MAX_ITEMS ? MENU_MAX_ITEMS : n;
    if (items && n > 0) memcpy(m->items, items, (size_t)m->n * sizeof items[0]);
    m->anchor_x = x;
    m->anchor_y = y;
    menu_measure(a, m);

    m->surface = wl_compositor_create_surface(a->compositor);
    if (!m->surface) { free(m); return NULL; }
    m->xdg_surface = xdg_wm_base_get_xdg_surface(a->wm_base, m->surface);
    if (!m->xdg_surface) { wl_surface_destroy(m->surface); free(m); return NULL; }
    xdg_surface_add_listener(m->xdg_surface, &popup_surface_listener, m);

    struct xdg_positioner *pos = xdg_wm_base_create_positioner(a->wm_base);
    if (!pos) {
        xdg_surface_destroy(m->xdg_surface);
        wl_surface_destroy(m->surface);
        free(m);
        return NULL;
    }
    xdg_positioner_set_size(pos, m->w, m->h);
    if (parent) {
        xdg_positioner_set_anchor_rect(pos, 0, y, parent->w, 20);
        xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_RIGHT);
        xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_RIGHT);
    } else {
        /* Windows 10 context menu: top-left corner sits at the cursor and
         * the menu grows down/right. TOP_LEFT gravity would grow it UP/left
         * (bottom-right at the cursor), which is why menus kept appearing
         * above the pointer. */
        xdg_positioner_set_anchor_rect(pos, x, y, 1, 1);
        xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    }
    /* Let the compositor flip/slide at screen edges, like Windows does. */
    xdg_positioner_set_constraint_adjustment(pos,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X |
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y |
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);
    /* A true xdg_popup (never a second toplevel), with a pointer grab. */
    m->popup = xdg_surface_get_popup(m->xdg_surface,
                                     parent ? parent->xdg_surface : a->xdg_surface,
                                     pos);
    xdg_positioner_destroy(pos);
    if (!m->popup) {
        xdg_surface_destroy(m->xdg_surface);
        wl_surface_destroy(m->surface);
        free(m);
        return NULL;
    }
    xdg_popup_add_listener(m->popup, &popup_listener, m);
    /* Set only after the popup role exists: setting window geometry before
       get_popup() makes the compositor raise "xdg_surface must have a role". */
    xdg_surface_set_window_geometry(m->xdg_surface, 0, 0, m->w, m->h);
    if (a->seat) xdg_popup_grab(m->popup, a->seat, serial);
    if (wl_surface_get_version(m->surface) >= 3 && a->scale > 0)
        wl_surface_set_buffer_scale(m->surface, a->scale);
    wl_surface_commit(m->surface);
    return m;
}

static void menu_retired_drop(Menu *m)
{
    if (!m) return;
    App *a = m->app;
    Menu **link = a ? &a->retired_menus : NULL;
    if (link) {
        while (*link && *link != m) link = &(*link)->retired_next;
        if (*link == m) *link = m->retired_next;
    }
    m->retired_next = NULL;
    free(m);
}

static void menu_retired_cleanup(App *a)
{
    Menu *m = a->retired_menus;
    a->retired_menus = NULL;
    while (m) {
        Menu *next = m->retired_next;
        for (int i = 0; i < 2; i++) shm_buffer_destroy(&m->bufs[i]);
        m->retired_next = NULL;
        free(m);
        m = next;
    }
}

static void menu_close(Menu *m)
{
    if (!m) return;
    App *a = m->app;
    if (a) {
        if (a->menu == m) a->menu = NULL;
        if (a->pointer_menu == m) a->pointer_menu = NULL;
    }

    if (m->frame_cb) { wl_callback_destroy(m->frame_cb); m->frame_cb = NULL; }
    if (m->popup) { xdg_popup_destroy(m->popup); m->popup = NULL; }
    if (m->xdg_surface) { xdg_surface_destroy(m->xdg_surface); m->xdg_surface = NULL; }
    if (m->surface) { wl_surface_destroy(m->surface); m->surface = NULL; }

    int pending = 0;
    for (int i = 0; i < 2; i++) {
        ShmBuf *b = &m->bufs[i];
        if (!b->buffer) continue;
        b->owner = m;
        if (b->busy) { b->retired = 1; pending++; }
        else shm_buffer_destroy(b);
    }
    if (pending && !a) {
        for (int i = 0; i < 2; i++)
            if (m->bufs[i].retired) shm_buffer_destroy(&m->bufs[i]);
        pending = 0;
    }
    /* The compositor still has wl_buffer proxies whose release events carry
     * &m->bufs[i] as listener data. Keep the Menu alive until they fire. */
    if (pending && a) {
        m->pending_bufs = pending;
        m->retired_next = a->retired_menus;
        a->retired_menus = m;
        return;
    }
    free(m);
}

static int menu_hit(const Menu *m, double x, double y)
{
    if (x < 0 || y < 0 || x > m->w || y > m->h) return -1;
    /* Hit testing follows what is drawn: convert the viewport y into
     * content-space y using the same scroll offset as menu_paint(). */
    double vy = y + m->scroll;
    int cy = 5;
    for (int i = 0; i < m->n; i++) {
        int hh = m->items[i].kind == 1 ? 9 : 26;
        if (vy >= cy && vy < cy + hh)
            return m->items[i].kind == 1 ? -1 : i;
        cy += hh;
    }
    return -1;
}

static void menu_open_root(App *a, uint32_t serial, int x, int y);

static void menu_build_sub(App *a, Menu *parent, int idx, uint32_t serial)
{
    MenuItem items[MENU_MAX_ITEMS];
    int n = 0;
    int id = parent->items[idx].id;
    if (id == SUB_VIEW) {
        /* Build into a temporary menu just to reuse mitem(), then copy. */
        Menu tmp; memset(&tmp, 0, sizeof tmp);
        mitem(&tmp, 3, A_VIEW_TILES, "Large icons", "", 1)->checked = a->view == VIEW_TILES;
        mitem(&tmp, 3, A_VIEW_ICONS, "Medium icons", "", 1)->checked = a->view == VIEW_ICONS;
        mitem(&tmp, 3, A_VIEW_LIST, "Small icons", "", 1)->checked = a->view == VIEW_LIST;
        mitem(&tmp, 3, A_VIEW_DETAILS, "Details", "", 1)->checked = a->view == VIEW_DETAILS;
        n = tmp.n;
        memcpy(items, tmp.items, (size_t)n * sizeof items[0]);
    } else if (id == SUB_SORT) {
        Menu tmp; memset(&tmp, 0, sizeof tmp);
        mitem(&tmp, 3, A_SORT_NAME, "Name", "", 1)->checked = a->sort_by == SORT_NAME;
        mitem(&tmp, 3, A_SORT_DATE, "Date modified", "", 1)->checked = a->sort_by == SORT_DATE;
        mitem(&tmp, 3, A_SORT_TYPE, "Type", "", 1)->checked = a->sort_by == SORT_TYPE;
        mitem(&tmp, 3, A_SORT_SIZE, "Size", "", 1)->checked = a->sort_by == SORT_SIZE;
        msep(&tmp);
        mitem(&tmp, 3, A_SORT_ASC, "Ascending", "", 1)->checked = !a->sort_desc;
        mitem(&tmp, 3, A_SORT_DESC, "Descending", "", 1)->checked = a->sort_desc;
        n = tmp.n;
        memcpy(items, tmp.items, (size_t)n * sizeof items[0]);
    } else if (id == SUB_GROUP) {
        Menu tmp; memset(&tmp, 0, sizeof tmp);
        mitem(&tmp, 3, A_GROUP_NONE, "(None)", "", 1)->checked = a->group_by == GROUP_NONE;
        mitem(&tmp, 3, A_GROUP_TYPE, "Type", "", 1)->checked = a->group_by == GROUP_TYPE;
        mitem(&tmp, 3, A_GROUP_DATE, "Date modified", "", 1)->checked = a->group_by == GROUP_DATE;
        n = tmp.n;
        memcpy(items, tmp.items, (size_t)n * sizeof items[0]);
    } else if (id == SUB_NEW) {
        Menu tmp; memset(&tmp, 0, sizeof tmp);
        mitem(&tmp, 0, A_NEW_FOLDER, "Folder", "", 1);
        mitem(&tmp, 0, A_NEW_SHORTCUT, "Shortcut", "", 1);
        mitem(&tmp, 0, A_NEW_TEXT, "Text Document", "", 1);
        mitem(&tmp, 0, A_NEW_ZIP, "Compressed (zipped) Folder", "", 0);
        n = tmp.n;
        memcpy(items, tmp.items, (size_t)n * sizeof items[0]);
    } else if (id == SUB_COMPRESS) {
        Menu tmp; memset(&tmp, 0, sizeof tmp);
        mitem(&tmp, 0, A_COMPRESS_TARGZ, "TAR.GZ archive (.tar.gz)", "", 1);
        mitem(&tmp, 0, A_COMPRESS_ZIP, "ZIP archive (.zip)", "", 1);
        mitem(&tmp, 0, A_COMPRESS_TAR, "TAR archive (.tar)", "", 1);
        n = tmp.n;
        memcpy(items, tmp.items, (size_t)n * sizeof items[0]);
    } else if (id == SUB_OPENWITH) {
        const char *path = NULL;
        if (a->ctx_kind == CTX_FILE && a->ctx_index >= 0 && a->ctx_index < a->n_ents)
            path = a->ents[a->ctx_index].path;
        const char *mime = path ? mime_for(path) : "";
        int current = path ? find_app_by_id(a, default_app_id(a, mime)) : -1;
        int choices[A_APP_MAX - A_APP_BASE];
        int count = path ? app_choices_for_mime(a, mime, choices,
                                                A_APP_MAX - A_APP_BASE) : 0;
        Menu tmp; memset(&tmp, 0, sizeof tmp);
        for (int i = 0; i < count && tmp.n < MENU_MAX_ITEMS - 2; i++) {
            int index = choices[i];
            char label[96];
            snprintf(label, sizeof label, "%s%s", a->apps[index].name,
                     index == current ? " (default)" : "");
            MenuItem *ap = mitem(&tmp, 0, A_APP_BASE + index, label, "", 1);
            snprintf(ap->icon, sizeof ap->icon, "%s", a->apps[index].icon);
        }
        if (!tmp.n) mitem(&tmp, 0, A_CHOOSE_DEFAULT,
                          "Default application", "", path != NULL);
        else {
            msep(&tmp);
            mitem(&tmp, 0, A_CHOOSE_DEFAULT, "Choose default app...", "",
                  path != NULL);
        }
        n = tmp.n;
        memcpy(items, tmp.items, (size_t)n * sizeof items[0]);
    }
    if (!n) return;
    int y = menu_item_y(parent, idx);
    Menu *child = menu_create(a, parent, serial, parent->w, y, items, n,
                              id == SUB_OPENWITH ? 420 : 0);
    if (child) parent->items[idx].sub = child;
}

static void menu_clear_children(Menu *m);

static void menu_close_rec(Menu *m)
{
    if (!m) return;
    menu_clear_children(m);
    menu_close(m);
}

static void menu_close_tree(App *a)
{
    if (!a->menu) return;
    menu_close_rec(a->menu);
    a->menu = NULL;
    a->pointer_menu = NULL;
}

/* ------------------------------------------------------------------ */
/*  Actions and context menus                                          */
/* ------------------------------------------------------------------ */

static void properties_entry(App *a, Entry *e)
{
    Dialog *d = &a->dialog;
    memset(d, 0, sizeof *d);
    d->type = 3;
    snprintf(d->title, sizeof d->title, "%s Properties", e->name);
    char size[64], date[64], perm[16];
    entry_size_text(a, e, size, sizeof size);
    fmt_date(date, sizeof date, e->mtime);
    mode_t m = e->mode;
    snprintf(perm, sizeof perm, "%c%c%c%c%c%c%c%c%c",
             S_ISDIR(m) ? 'd' : (S_ISLNK(m) ? 'l' : '-'),
             m & S_IRUSR ? 'r' : '-', m & S_IWUSR ? 'w' : '-',
             m & S_IXUSR ? 'x' : '-', m & S_IRGRP ? 'r' : '-',
             m & S_IWGRP ? 'w' : '-', m & S_IXGRP ? 'x' : '-',
             m & S_IROTH ? 'r' : '-', m & S_IWOTH ? 'w' : '-');
    snprintf(d->lines[d->nlines++], 256, "Type: %s", e->type);
    snprintf(d->lines[d->nlines++], 256, "Location: %s", a->cwd);
    snprintf(d->lines[d->nlines++], 256, "Size: %s", size);
    snprintf(d->lines[d->nlines++], 256, "Modified: %s", date);
    snprintf(d->lines[d->nlines++], 256, "Permissions: %s", perm);
    a->dirty = 1;
    dialog_window_open(a);
}

static void properties_drive(App *a, Drive *d)
{
    Entry e;
    memset(&e, 0, sizeof e);
    snprintf(e.name, sizeof e.name, "%s", d->label[0] ? d->label : d->dev);
    snprintf(e.type, sizeof e.type, "%s%s", "Local Disk",
             d->removable ? " (Removable)" : "");
    snprintf(e.icon, sizeof e.icon, "%s", d->icon);
    e.size = 0;
    e.mode = S_IFDIR | 0755;
    properties_entry(a, &e);
    Dialog *dlg = &a->dialog;
    dlg->nlines = 0;
    snprintf(dlg->lines[dlg->nlines++], 256, "Device: %s", d->dev);
    snprintf(dlg->lines[dlg->nlines++], 256, "File system: %s",
             d->fstype[0] ? d->fstype : "unmounted");
    snprintf(dlg->lines[dlg->nlines++], 256, "Capacity: %s", d->size);
    snprintf(dlg->lines[dlg->nlines++], 256, "Mounted at: %s",
             d->mounted ? d->mount : "not mounted");
    if (d->mounted) {
        snprintf(dlg->lines[dlg->nlines++], 256, "Space: %.0f%% used, %s",
                 d->used * 100.0, d->avail);
    }
    dialog_window_open(a);
}

static void action_activate(App *a, int id)
{
    Entry *e = NULL;
    if (a->ctx_kind == CTX_FILE && a->ctx_index >= 0 &&
        a->ctx_index < a->n_ents) e = &a->ents[a->ctx_index];
    Drive *d = NULL;
    if (a->ctx_kind == CTX_DRIVE && a->ctx_index >= 0 &&
        a->ctx_index < a->n_drives) d = &a->drives[a->ctx_index];

    if (id >= A_APP_BASE && id < A_APP_MAX) {
        launch_app(a, id - A_APP_BASE, e ? e->path : NULL);
        return;
    }
    switch (id) {
    case A_OPEN:
        if (d) {
            if (d->mounted) navigate(a, d->mount, 1);
            else drive_job(a, d, 0);
        } else if (a->search_active) {
            /* Results are paths anywhere under cwd: reveal them in their own
             * folder instead of opening a file or descending into a folder. */
            if (e) search_accept_path(a, e->path);
            else if (a->sel >= 0 && a->sel < a->n_ents)
                search_accept_path(a, a->ents[a->sel].path);
        } else if (e) {
            if (e->is_dir) navigate(a, e->path, 1);
            else open_default_or_choose(a, e->path);
        }
        break;
    case A_CHOOSE_DEFAULT:
        if (e && !e->is_dir) choose_default_dialog(a, e->path, 1);
        break;
    case A_OPEN_NEW:
        if (e && e->is_dir) {
            const char *av[] = { "/proc/self/exe", e->path, NULL };
            spawn_detached(av);
        }
        break;
    case A_PIN:
        if (e && e->is_dir) toggle_favorite(a, e->path, 1);
        break;
    case A_UNPIN:
        if (e && e->is_dir) toggle_favorite(a, e->path, 0);
        break;
    case A_CUT:
    case A_COPY: {
        int idx[512];
        int n = selected_indices(a, idx, 512);
        a->n_clip = 0;
        for (int i = 0; i < n && i < 64; i++)
            snprintf(a->clipboard[a->n_clip++], PATH_MAX, "%s",
                     a->ents[idx[i]].path);
        a->clip_cut = id == A_CUT;
        clipboard_publish(a);
        status_set(a, "%s %d item%s", id == A_CUT ? "Cut" : "Copied",
                   a->n_clip, a->n_clip == 1 ? "" : "s");
        /* Confirm the staged entries with the same full-lap accent used after
         * a paste/drop.  They are already selected, so start here rather than
         * waiting for a rescan to re-apply the selection. */
        char paths[64][PATH_MAX];
        int arm_n = a->n_clip < 64 ? a->n_clip : 64;
        for (int i = 0; i < arm_n; i++)
            snprintf(paths[i], PATH_MAX, "%s", a->clipboard[i]);
        post_xfer_arm(a, a->cwd, paths, arm_n);
        if (a->border_anim_enabled && a->post_armed)
            a->post_sel_anim_start = mono_sec();
        break;
    }
    case A_COPY_PATH:
        if (e) {
            clipboard_publish_text(a, e->path);
            status_set(a, "Copied path: %s", e->path);
        }
        break;
    case A_SHORTCUT:
        if (e) do_shortcut(a, e->path);
        break;
    case A_DELETE:
        do_delete(a);
        break;
    case A_DELETE_PERMANENT:
        do_delete_permanent(a);
        break;
    case A_RESTORE:
        do_restore(a);
        break;
    case A_RENAME:
        if (e) do_rename(a, e->path);
        break;
    case A_PROPERTIES:
        if (d) properties_drive(a, d);
        else if (e) properties_entry(a, e);
        else {
            struct statvfs sv;
            char line[256];
            memset(&a->dialog, 0, sizeof a->dialog);
            a->dialog.type = 3;
            snprintf(a->dialog.title, sizeof a->dialog.title, "Folder Properties");
            snprintf(a->dialog.lines[a->dialog.nlines++], 256, "Location: %s", a->cwd);
            if (statvfs(a->cwd, &sv) == 0) {
                double used = 1.0 - (double)sv.f_bavail / (double)sv.f_blocks;
                char avail[64];
                fmt_size(avail, sizeof avail,
                         (off_t)sv.f_bavail * (off_t)sv.f_frsize);
                snprintf(line, sizeof line, "Disk: %.0f%% used, %s", used * 100.0, avail);
                snprintf(a->dialog.lines[a->dialog.nlines++], 256, "%s", line);
            }
            snprintf(a->dialog.lines[a->dialog.nlines++], 256, "Items: %d", a->n_ents);
            a->dirty = 1;
            dialog_window_open(a);
        }
        break;
    /* Results stay in list mode so the containing directory has a line under
     * each name; the choice is remembered for when search closes. */
    case A_VIEW_LIST:
        if (a->search_active) { a->saved_view = VIEW_LIST; break; }
        a->view = VIEW_LIST; a->dirty = 1; break;
    case A_VIEW_ICONS:
        if (a->search_active) { a->saved_view = VIEW_ICONS; break; }
        a->view = VIEW_ICONS; a->dirty = 1; break;
    case A_VIEW_DETAILS:
        if (a->search_active) { a->saved_view = VIEW_DETAILS; break; }
        a->view = VIEW_DETAILS; a->dirty = 1; break;
    case A_VIEW_TILES:
        if (a->search_active) { a->saved_view = VIEW_TILES; break; }
        a->view = VIEW_TILES; a->dirty = 1; break;
    case A_SORT_NAME: a->sort_by = SORT_NAME; a->sort_fix_valid = 0; search_sort(a); break;
    case A_SORT_DATE: a->sort_by = SORT_DATE; a->sort_fix_valid = 0; search_sort(a); break;
    case A_SORT_TYPE: a->sort_by = SORT_TYPE; a->sort_fix_valid = 0; search_sort(a); break;
    case A_SORT_SIZE: a->sort_by = SORT_SIZE; a->sort_fix_valid = 0; search_sort(a); break;
    case A_SORT_ASC: a->sort_desc = 0; a->sort_fix_valid = 0; search_sort(a); break;
    case A_SORT_DESC: a->sort_desc = 1; a->sort_fix_valid = 0; search_sort(a); break;
    case A_GROUP_NONE: a->group_by = GROUP_NONE; a->sort_fix_valid = 0; search_sort(a); break;
    case A_GROUP_TYPE: a->group_by = GROUP_TYPE; a->sort_fix_valid = 0; search_sort(a); break;
    case A_GROUP_DATE: a->group_by = GROUP_DATE; a->sort_fix_valid = 0; search_sort(a); break;
    case A_NEW_FOLDER: case A_NEW_TEXT: case A_NEW_ZIP: do_new_item(a, id); break;
    case A_NEW_SHORTCUT: {
        char p[PATH_MAX];
        path_join(p, sizeof p, a->cwd, "Shortcut.desktop");
        FILE *f = fopen(p, "w");
        if (f) {
            fprintf(f, "[Desktop Entry]\nType=Application\nName=Shortcut\n"
                    "Exec=xdg-open .\nIcon=folder\n");
            fclose(f);
        }
        dir_load(a, a->cwd);
        do_rename(a, p);
        break;
    }
    case A_REFRESH:
        drive_refresh(a);
        a->sort_fix_valid = 0;
        /* Deep changes do not bump the top folder's mtime, so a manual
         * refresh must not trust cached folder sizes. */
        a->n_counts = 0;
        dir_load(a, a->cwd);
        break;
    case A_PASTE:
    case A_PASTE_INTO: {
        int cut = 0;
        char dest[PATH_MAX] = { 0 };
        /* A folder's context-menu Paste targets that folder; the background
         * menu and Ctrl+V keep targeting the directory we are viewing. */
        if (id == A_PASTE_INTO && e && e->is_dir) {
            snprintf(dest, sizeof dest, "%s", e->path);
            sort_freeze_dir(a, dest);
        }
        if (clipboard_fetch(a, &cut, dest))
            do_paste(a, dest[0] ? dest : NULL);
        break;
    }
    case A_UNDO:
        if (a->last_cut[0]) { snprintf(a->clipboard[0], PATH_MAX, "%s", a->last_cut);
                              a->n_clip = 1; a->clip_cut = 1; }
        status_set(a, "Nothing to undo");
        break;
    case A_SELECT_ALL:
        post_xfer_disarm(a);
        for (int i = 0; i < a->n_ents; i++) a->selected[i] = 1;
        a->n_selected = a->n_ents;
        a->dirty = 1;
        break;
    case A_HIDDEN:
        a->show_hidden = !a->show_hidden;
        dir_load(a, a->cwd);
        status_set(a, a->show_hidden ? "Showing hidden files" : "Hidden files hidden");
        break;
    case A_GO_BACK: go_hist(a, -1); break;
    case A_GO_FORWARD: go_hist(a, 1); break;
    case A_GO_UP: {
        char parent[PATH_MAX];
        snprintf(parent, sizeof parent, "%s", a->cwd);
        char *slash = strrchr(parent, '/');
        if (slash && slash != parent) *slash = '\0';
        else snprintf(parent, sizeof parent, "/");
        navigate(a, parent, 1);
        break;
    }
    case A_GO_HOME: {
        const char *home = getenv("HOME");
        if (home) navigate(a, home, 1);
        break;
    }
    case A_MENU:
        if (a->menu) menu_close_tree(a);
        else {
            a->ctx_kind = CTX_BACKGROUND;
            a->ctx_index = -1;
            menu_open_root(a, a->pointer_serial, 88, 44);
        }
        break;
    case A_DRIVE_OPEN:
        if (d) {
            if (d->mounted) navigate(a, d->mount, 1);
            else status_set(a, "%s is not mounted", d->dev);
        }
        break;
    case A_DRIVE_MOUNT: if (d) drive_job(a, d, 0); break;
    case A_DRIVE_UNMOUNT: if (d) drive_job(a, d, 1); break;
    case A_DRIVE_EJECT: if (d) drive_job(a, d, 2); break;
    case A_EXTRACT_HERE:
        if (e) do_extract(a, e->path);
        break;
    case A_COMPRESS_TARGZ:
    case A_COMPRESS_TAR:
    case A_COMPRESS_ZIP: {
        int fmt = (id == A_COMPRESS_ZIP) ? 2 : (id == A_COMPRESS_TAR) ? 1 : 0;
        int idx[64];
        int n = selected_indices(a, idx, 64);
        /* if right-clicked item isn't in selection, act on it alone */
        int ctx_in_sel = 0;
        if (e) {
            for (int i = 0; i < n; i++) if (idx[i] == a->ctx_index) { ctx_in_sel = 1; break; }
        }
        char paths[64][PATH_MAX];
        int pn = 0;
        if (n > 1 && ctx_in_sel) {
            for (int i = 0; i < n && pn < 64; i++)
                snprintf(paths[pn++], PATH_MAX, "%s", a->ents[idx[i]].path);
        } else if (e) {
            snprintf(paths[pn++], PATH_MAX, "%s", e->path);
        }
        if (pn <= 0) break;
        if (pn == 1) {
            do_compress(a, paths, pn, fmt, NULL);
        } else {
            /* prompt for name */
            g_compress_n = pn;
            g_compress_fmt = fmt;
            for (int i = 0; i < pn; i++)
                snprintf(g_compress_paths[i], PATH_MAX, "%s", paths[i]);
            const char *def = "Archive";
            dialog_open(a, 6, "Create archive", def, NULL);
        }
        break;
    }
    case A_QUIT: a->quit = 1; break;
    default: break;
    }
}

static void menu_open_root(App *a, uint32_t serial, int x, int y)
{
    MenuItem items[MENU_MAX_ITEMS];
    int n = 0;
    Menu tmp;
    memset(&tmp, 0, sizeof tmp);
    Menu *m = &tmp;

    if (a->ctx_kind == CTX_FILE && a->ctx_index >= 0 &&
        a->ctx_index < a->n_ents) {
        Entry *e = &a->ents[a->ctx_index];
        mitem(m, 0, A_OPEN, "Open", "Enter", 1);
        if (e->is_dir) mitem(m, 0, A_OPEN_NEW, "Open in new window", "", 1);
        else mitem(m, 2, SUB_OPENWITH, "Open with", "", 1);
        mitem(m, 0, is_favorite(a, e->path) ? A_UNPIN : A_PIN,
              is_favorite(a, e->path) ? "Unpin from Quick access" :
              "Pin to Quick access", "", e->is_dir);
        msep(m);
        mitem(m, 0, A_CUT, "Cut", "Ctrl+X", 1);
        mitem(m, 0, A_COPY, "Copy", "Ctrl+C", 1);
        if (e->is_dir)
            mitem(m, 0, A_PASTE_INTO, "Paste", "", clipboard_has(a));
        mitem(m, 0, A_COPY_PATH, "Copy as path", "", 1);
        mitem(m, 0, A_SHORTCUT, "Create shortcut", "", 1);
        msep(m);
        if (archive_is_supported_name(e->name))
            mitem(m, 0, A_EXTRACT_HERE, "Extract here", "", 1);
        mitem(m, 2, SUB_COMPRESS, "Compress to", "", 1);
        msep(m);
        int in_trash = path_is_trash(a->cwd);
        mitem(m, 0, in_trash ? A_RESTORE : A_DELETE,
              in_trash ? "Restore" : "Move to Trash", "Del", 1);
        mitem(m, 0, A_DELETE_PERMANENT, "Delete permanently", "Shift+Del", 1);
        mitem(m, 0, A_RENAME, "Rename", "F2", 1);
        msep(m);
        mitem(m, 0, A_PROPERTIES, "Properties", "Alt+Enter", 1);
    } else if (a->ctx_kind == CTX_DRIVE && a->ctx_index >= 0 &&
               a->ctx_index < a->n_drives) {
        Drive *d = &a->drives[a->ctx_index];
        mitem(m, 0, A_DRIVE_OPEN, "Open", "", d->mounted);
        mitem(m, 0, A_DRIVE_MOUNT, "Mount", "", !d->mounted);
        mitem(m, 0, A_DRIVE_UNMOUNT, "Unmount", "", d->mounted);
        if (d->removable) mitem(m, 0, A_DRIVE_EJECT, "Eject", "", 1);
        msep(m);
        mitem(m, 0, A_PROPERTIES, "Properties", "", 1);
    } else {
        /* Windows 10 File Explorer background menu, in its native order. */
        mitem(m, 2, SUB_VIEW, "View", "", 1);
        mitem(m, 2, SUB_SORT, "Sort by", "", 1);
        mitem(m, 2, SUB_GROUP, "Group by", "", 1);
        msep(m);
        mitem(m, 2, SUB_NEW, "New", "", 1);
        msep(m);
        mitem(m, 0, A_REFRESH, "Refresh", "F5", 1);
        mitem(m, 0, A_PASTE, "Paste", "Ctrl+V", clipboard_has(a));
        msep(m);
        mitem(m, 3, A_HIDDEN, "Hidden files", "Ctrl+H", 1)->checked =
            a->show_hidden;
        msep(m);
        mitem(m, 0, A_PROPERTIES, "Properties", "", 1);
    }
    n = m->n;
    memcpy(items, tmp.items, (size_t)n * sizeof items[0]);
    menu_close_tree(a);
    a->menu = menu_create(a, NULL, serial, x, y, items, n, 0);
    a->dirty = 1;
}

/* ------------------------------------------------------------------ */
/*  Drawing                                                            */
/* ------------------------------------------------------------------ */

static cairo_surface_t *cairo_surface_from_pixbuf(const GdkPixbuf *pb)
{
    if (!pb) return NULL;
    int w = gdk_pixbuf_get_width(pb);
    int h = gdk_pixbuf_get_height(pb);
    int stride = gdk_pixbuf_get_rowstride(pb);
    int nchan = gdk_pixbuf_get_n_channels(pb);
    int bps = gdk_pixbuf_get_bits_per_sample(pb);
    if (w <= 0 || h <= 0 || bps != 8 || (nchan != 3 && nchan != 4))
        return NULL;

    cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (cairo_surface_status(sf) != CAIRO_STATUS_SUCCESS) return NULL;
    unsigned char *dst = cairo_image_surface_get_data(sf);
    int dst_stride = cairo_image_surface_get_stride(sf);
    const unsigned char *src = gdk_pixbuf_get_pixels(pb);
    for (int y = 0; y < h; y++) {
        const unsigned char *srow = src + y * stride;
        uint32_t *drow = (uint32_t *)(dst + y * dst_stride);
        for (int x = 0; x < w; x++) {
            unsigned char r = srow[x * nchan + 0];
            unsigned char g = srow[x * nchan + 1];
            unsigned char b = srow[x * nchan + 2];
            unsigned char a = (nchan == 4) ? srow[x * nchan + 3] : 255;
            if (a < 255) {
                r = (unsigned char)((r * a + 127) / 255);
                g = (unsigned char)((g * a + 127) / 255);
                b = (unsigned char)((b * a + 127) / 255);
            }
            drow[x] = ((uint32_t)a << 24) | ((uint32_t)r << 16) |
                      ((uint32_t)g << 8) | (uint32_t)b;
        }
    }
    cairo_surface_mark_dirty(sf);
    return sf;
}

static cairo_surface_t *load_icon_file(const char *path, int px)
{
    if (!path || !*path) return NULL;
    GError *err = NULL;
    GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_scale(path, px, px, TRUE, &err);
    if (!pb) { if (err) g_error_free(err); return NULL; }
    cairo_surface_t *sf = cairo_surface_from_pixbuf(pb);
    g_object_unref(pb);
    return sf;
}

static cairo_surface_t *load_themed_icon_surface(const char *icon, int px,
                                                 const char *theme)
{
    if (!icon || !*icon) return NULL;
    char namebuf[PATH_MAX];
    const char *name = icon;
    if (icon[0] == '~') {
        const char *home = getenv("HOME");
        if (home) { snprintf(namebuf, sizeof namebuf, "%s%s", home, icon + 1); name = namebuf; }
    }
    if (name[0] == '/') {
        cairo_surface_t *sf = load_icon_file(name, px);
        if (sf) return sf;
        char p2[PATH_MAX];
        snprintf(p2, sizeof p2, "%s.png", name);
        return load_icon_file(p2, px);
    }

    char base[256];
    snprintf(base, sizeof base, "%s", name);
    size_t bl = strlen(base);
    if (bl > 4 && (!strcasecmp(base + bl - 4, ".png") || !strcasecmp(base + bl - 4, ".svg") ||
                   !strcasecmp(base + bl - 4, ".xpm")))
        base[bl - 4] = '\0';

    const char *home = getenv("HOME");
    const char *themes[8];
    int nt = 0;
    if (theme && *theme) themes[nt++] = theme;
    if (!theme || strcasecmp(theme, "hicolor") != 0) themes[nt++] = "hicolor";
    themes[nt++] = "Adwaita";
    themes[nt++] = "breeze";
    themes[nt] = NULL;
    const char *sizes[] = { "scalable", "256x256", "128x128", "64x64", "48x48", "32x32", NULL };
    const char *exts[] = { ".png", ".svg", ".xpm", NULL };
    const char *cats[] = { "apps", "applications", "mimetypes", "places", "devices", NULL };

    const char *pixdirs[] = { "/usr/share/pixmaps", "/usr/local/share/pixmaps", NULL };
    for (int d = 0; pixdirs[d]; d++) {
        for (int e = 0; exts[e]; e++) {
            char p[PATH_MAX];
            snprintf(p, sizeof p, "%s/%s%s", pixdirs[d], base, exts[e]);
            if (access(p, R_OK) == 0) {
                cairo_surface_t *sf = load_icon_file(p, px);
                if (sf) return sf;
            }
        }
    }

    for (int t = 0; themes[t]; t++) {
        for (int s = 0; sizes[s]; s++) {
            for (int c = 0; cats[c]; c++) {
                char roots[4][PATH_MAX];
                int nr = 0;
                snprintf(roots[nr++], sizeof roots[0], "/usr/share/icons/%s/%s/%s", themes[t], sizes[s], cats[c]);
                snprintf(roots[nr++], sizeof roots[0], "/usr/local/share/icons/%s/%s/%s", themes[t], sizes[s], cats[c]);
                if (home) {
                    snprintf(roots[nr++], sizeof roots[0], "%s/.local/share/icons/%s/%s/%s", home, themes[t], sizes[s], cats[c]);
                    snprintf(roots[nr++], sizeof roots[0], "%s/.icons/%s/%s/%s", home, themes[t], sizes[s], cats[c]);
                }
                for (int r = 0; r < nr; r++) {
                    for (int e = 0; exts[e]; e++) {
                        char p[PATH_MAX];
                        snprintf(p, sizeof p, "%s/%s%s", roots[r], base, exts[e]);
                        if (access(p, R_OK) == 0) {
                            cairo_surface_t *sf = load_icon_file(p, px);
                            if (sf) return sf;
                        }
                    }
                }
            }
        }
    }

    if (home) {
        char p[PATH_MAX];
        for (int e = 0; exts[e]; e++) {
            snprintf(p, sizeof p, "%s/.local/share/pixmaps/%s%s", home, base, exts[e]);
            if (access(p, R_OK) == 0) { cairo_surface_t *sf = load_icon_file(p, px); if (sf) return sf; }
        }
    }
    return NULL;
}

static cairo_surface_t *icon_get(App *a, const char *name, double logical,
                                 int big)
{
    int px = (int)ceil(logical * (double)a->scale);
    if (px < 8) px = 8;
    if (px > 512) px = 512;
    for (int i = 0; i < a->n_icons; i++)
        if (a->icons[i].px == px && a->icons[i].big == big &&
            !strcmp(a->icons[i].name, name)) {
            a->icons[i].used = ++a->icon_clock;
            return a->icons[i].sf;
        }
    cairo_surface_t *sf = NULL;
    /* Keep jtfiles' own folder/drive/trash/nav glyphs; use themed icons for
     * regular file types when available. */
    if (name && strncmp(name, "folder", 6) != 0 &&
        strcmp(name, "user-trash") != 0 && strcmp(name, "user-home") != 0 &&
        strcmp(name, "user-desktop") != 0 && strcmp(name, "folder-download") != 0 &&
        strcmp(name, "drive-harddisk") != 0 && strcmp(name, "media-optical") != 0 &&
        strcmp(name, "go-previous") != 0 && strcmp(name, "go-next") != 0 &&
        strcmp(name, "go-up") != 0 && strcmp(name, "view-refresh") != 0 &&
        strcmp(name, "system-search") != 0 && strcmp(name, "open-menu") != 0 &&
        strcmp(name, "view-list") != 0 && strcmp(name, "view-grid") != 0)
        sf = load_themed_icon_surface(name, px, a->icon_theme);
    if (!sf)
        sf = big ? icon_load_big(name, px) : icon_load(name, px);
    int slot;
    if (a->n_icons < ICON_CACHE_MAX) {
        slot = a->n_icons++;
    } else {
        /* Evict the least recently used entry. The old time-in-milliseconds
         * modulo landed every miss in the same frame on one slot, so icons
         * were rasterized again on every frame once the cache filled up. */
        slot = 0;
        for (int i = 1; i < ICON_CACHE_MAX; i++)
            if (a->icons[i].used < a->icons[slot].used)
                slot = i;
    }
    if (a->icons[slot].sf) cairo_surface_destroy(a->icons[slot].sf);
    snprintf(a->icons[slot].name, sizeof a->icons[slot].name, "%s", name);
    a->icons[slot].px = px;
    a->icons[slot].big = big;
    a->icons[slot].used = ++a->icon_clock;
    a->icons[slot].sf = sf;
    return sf;
}

struct png_mem {
    const unsigned char *data;
    size_t len;
    size_t pos;
};

static cairo_status_t png_mem_read(void *closure, unsigned char *data,
                                   unsigned int length)
{
    struct png_mem *m = closure;
    if (m->pos + length > m->len) return CAIRO_STATUS_READ_ERROR;
    memcpy(data, m->data + m->pos, length);
    m->pos += length;
    return CAIRO_STATUS_SUCCESS;
}

static cairo_surface_t *png_surface_from_mem(const unsigned char *buf,
                                              size_t len)
{
    static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n',
                                          0x1a, '\n' };
    if (len < sizeof sig || memcmp(buf, sig, sizeof sig)) return NULL;
    struct png_mem m = { buf, len, 0 };
    cairo_surface_t *sf = cairo_image_surface_create_from_png_stream(
        png_mem_read, &m);
    if (sf && cairo_surface_status(sf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(sf);
        return NULL;
    }
    return sf;
}

/* Render the first page of a PDF with poppler. White background, same output
 * contract as the ffmpeg path: an ARGB32 Cairo surface for the PNG cache. */
/* poppler is not safe to drive from several worker threads at once; a bad
 * page can otherwise leave a half-rendered surface that looks like a missing
 * thumbnail. Keep all document/page work under one lock. */
static pthread_mutex_t pdf_mu = PTHREAD_MUTEX_INITIALIZER;

static cairo_surface_t *thumb_render_pdf_locked(const char *path, int px)
{
    GError *err = NULL;
    char *uri = g_filename_to_uri(path, NULL, &err);
    if (!uri) {
        if (err) g_clear_error(&err);
        return NULL;
    }
    PopplerDocument *doc = poppler_document_new_from_file(uri, NULL, &err);
    g_free(uri);
    if (!doc) {
        if (err) g_clear_error(&err);
        return NULL;
    }
    PopplerPage *page = poppler_document_get_page(doc, 0);
    if (!page) {
        g_object_unref(doc);
        return NULL;
    }

    double pw = 1.0, ph = 1.0;
    poppler_page_get_size(page, &pw, &ph);
    int dim = px & ~1;
    if (dim < 16) dim = 16;
    if (dim > 256) dim = 256;
    double side = pw > ph ? pw : ph;
    double scale = dim / side;
    int iw = (int)lround(pw * scale);
    int ih = (int)lround(ph * scale);
    if (iw < 1) iw = 1;
    if (ih < 1) ih = 1;

    cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                     iw, ih);
    if (sf && cairo_surface_status(sf) == CAIRO_STATUS_SUCCESS) {
        cairo_t *cr = cairo_create(sf);
        cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
        cairo_paint(cr);
        cairo_scale(cr, scale, scale);
        poppler_page_render(page, cr);
        cairo_show_page(cr);
        cairo_destroy(cr);
        if (cairo_surface_status(sf) != CAIRO_STATUS_SUCCESS) {
            cairo_surface_destroy(sf);
            sf = NULL;
        }
    } else if (sf) {
        cairo_surface_destroy(sf);
        sf = NULL;
    }
    g_object_unref(page);
    g_object_unref(doc);
    return sf;
}

static cairo_surface_t *thumb_render_pdf(const char *path, int px)
{
    pthread_mutex_lock(&pdf_mu);
    cairo_surface_t *sf = thumb_render_pdf_locked(path, px);
    pthread_mutex_unlock(&pdf_mu);
    return sf;
}

/* Render a still frame of an image or video with ffmpeg, straight into a
 * Cairo surface. No GStreamer, no GTK, no temporary thumbnail files. */
static cairo_surface_t *thumb_render(const char *path, int px)
{
    const char *dot = strrchr(path, '.');
    if (dot && !strcasecmp(dot, ".pdf"))
        return thumb_render_pdf(path, px);

    int dim = px & ~1;
    if (dim < 16) dim = 16;
    if (dim > 256) dim = 256;
    char filter[96];
    snprintf(filter, sizeof filter,
             "scale=%d:%d:force_original_aspect_ratio=decrease", dim, dim);

    /* Do not put "-ss 0" before -i: with the image2 demuxer ffmpeg treats
     * it as an input seek and can consume the only frame of a JPEG, producing
     * no output.  The first frame is already the default starting point. */
    char *av[] = {
        (char *)"ffmpeg", (char *)"-v", (char *)"error",
        (char *)"-i", (char *)path,
        (char *)"-an", (char *)"-frames:v", (char *)"1",
        (char *)"-vf", filter, (char *)"-f", (char *)"image2pipe",
        (char *)"-vcodec", (char *)"png", (char *)"-", NULL
    };

    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) return NULL;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return NULL; }
    if (pid == 0) {
        dup2(p[1], STDOUT_FILENO);
        close(p[0]);
        close(p[1]);
        /* ffmpeg writes decoding failures to stderr; keep them off the
           terminal since an unreadable file is an expected case here. */
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            if (devnull != STDERR_FILENO) close(devnull);
        }
        execvp("ffmpeg", av);
        _exit(127);
    }
    close(p[1]);

    size_t cap = 8192, len = 0;
    unsigned char *buf = malloc(cap);
    if (!buf) { close(p[0]); waitpid(pid, NULL, 0); return NULL; }
    for (;;) {
        if (len == cap) {
            if (cap >= 12u * 1024u * 1024u) break;
            size_t ncap = cap * 2;
            unsigned char *nb = realloc(buf, ncap);
            if (!nb) break;
            buf = nb;
            cap = ncap;
        }
        ssize_t n = read(p[0], buf + len, cap - len);
        if (n > 0) { len += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    close(p[0]);
    int status = 0;
    waitpid(pid, &status, 0);

    cairo_surface_t *sf = NULL;
    if (!WIFEXITED(status) || WEXITSTATUS(status) == 0)
        sf = png_surface_from_mem(buf, len);
    free(buf);
    return sf;
}

/* Thumbnails are rendered by one worker thread instead of forking ffmpeg from
 * the draw callback. The worker keeps a small on-disk cache (keyed by path,
 * mtime, size and pixel size), results are handed back through a pipe so the
 * main poll loop can install them without racing the worker. */
typedef struct ThumbReq {
    struct ThumbReq *prev, *next;
    char path[PATH_MAX];
    time_t mtime;
    off_t size;
    int px;
    unsigned gen;
} ThumbReq;

typedef struct ThumbRes {
    struct ThumbRes *next;
    char path[PATH_MAX];
    time_t mtime;
    long mtime_ns;          /* folder-size results only */
    off_t size;
    int px;
    unsigned gen;
    int kind;               /* 0 thumbnail, 1 folder content size */
    off_t count;
    int state;              /* size results: 1 final, 2 unavailable, 4 partial */
    cairo_surface_t *sf;
} ThumbRes;

static pthread_mutex_t thumb_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t thumb_cv = PTHREAD_COND_INITIALIZER;
static ThumbReq *thumb_q_head, *thumb_q_tail;
static ThumbRes *thumb_res_head, *thumb_res_tail;
static int thumb_q_len, thumb_stop, thumb_started;
static pthread_t thumb_tid[2];
static int thumb_wake[2] = { -1, -1 };
static char thumb_dir[PATH_MAX];

static uint64_t thumb_hash(const char *path, time_t mtime, off_t size, int px)
{
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    h ^= (uint64_t)(unsigned long long)mtime; h *= 1099511628211ULL;
    h ^= (uint64_t)(unsigned long long)size;  h *= 1099511628211ULL;
    h ^= (uint64_t)px;                        h *= 1099511628211ULL;
    return h;
}

static void thumb_cache_file(char *out, size_t n, const char *path,
                             time_t mtime, off_t size, int px)
{
    snprintf(out, n, "%s/%016llx.png", thumb_dir,
             (unsigned long long)thumb_hash(path, mtime, size, px));
}

static void thumb_cache_init(void)
{
    const char *base = getenv("XDG_CACHE_HOME");
    char parent[PATH_MAX];
    if (base && *base)
        snprintf(parent, sizeof parent, "%s", base);
    else {
        const char *home = getenv("HOME");
        snprintf(parent, sizeof parent, "%s/.cache",
                 home && *home ? home : "/tmp");
    }
    snprintf(thumb_dir, sizeof thumb_dir, "%s/jtfiles/thumbnails", parent);
    if (mkdir(parent, 0700) != 0 && errno != EEXIST) return;
    char jt[PATH_MAX];
    snprintf(jt, sizeof jt, "%s/jtfiles", parent);
    if (mkdir(jt, 0700) != 0 && errno != EEXIST) return;
    if (mkdir(thumb_dir, 0700) != 0 && errno != EEXIST) thumb_dir[0] = '\0';
}

static cairo_surface_t *thumb_cache_load(const char *path, time_t mtime,
                                          off_t size, int px)
{
    if (!thumb_dir[0]) return NULL;
    char file[PATH_MAX];
    thumb_cache_file(file, sizeof file, path, mtime, size, px);
    FILE *f = fopen(file, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 8 || sz > 12 * 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    unsigned char *buf = malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    cairo_surface_t *sf = got == (size_t)sz ? png_surface_from_mem(buf, got) : NULL;
    free(buf);
    return sf;
}

static void thumb_cache_save(const char *path, time_t mtime, off_t size, int px,
                             cairo_surface_t *sf)
{
    if (!thumb_dir[0] || !sf) return;
    char file[PATH_MAX], tmp[PATH_MAX];
    thumb_cache_file(file, sizeof file, path, mtime, size, px);
    snprintf(tmp, sizeof tmp, "%s.tmp.%d", file, (int)getpid());
    if (cairo_surface_write_to_png(sf, tmp) == CAIRO_STATUS_SUCCESS)
        (void)!rename(tmp, file);
    else
        (void)!unlink(tmp);
}

static int worker_submit(ThumbReq *r)
{
    if (!thumb_started) { free(r); return 0; }
    pthread_mutex_lock(&thumb_mu);
    if (thumb_stop || thumb_q_len >= THUMB_QUEUE_MAX || thumb_wake[1] < 0) {
        pthread_mutex_unlock(&thumb_mu);
        free(r);
        return 0;
    }
    /* Newest first: the items just scrolled into view get rendered first. */
    r->next = thumb_q_head;
    if (thumb_q_head) thumb_q_head->prev = r;
    thumb_q_head = r;
    if (!thumb_q_tail) thumb_q_tail = r;
    thumb_q_len++;
    pthread_cond_signal(&thumb_cv);
    pthread_mutex_unlock(&thumb_mu);
    return 1;
}

static int thumb_submit(const char *path, time_t mtime, off_t size,
                        int px, unsigned gen)
{
    ThumbReq *r = calloc(1, sizeof *r);
    if (!r) return 0;
    snprintf(r->path, sizeof r->path, "%s", path);
    r->mtime = mtime;
    r->size = size;
    r->px = px;
    r->gen = gen;
    return worker_submit(r);
}

/* ------------------------------------------------------------------ */
/*  Folder content sizes                                              */
/* ------------------------------------------------------------------ */

/* Sizes are measured on a pool of their own so a multi-second walk can
 * never starve thumbnail rendering.  The requested folder is split into one
 * job per top-level subfolder, jobs report into a shared aggregate, and the
 * aggregate posts throttled partial totals.  Every stage checks the
 * navigation generation, so leaving the folder cancels the work. */
typedef struct SizeAgg SizeAgg;
typedef struct SizeJob SizeJob;

struct SizeAgg {
    SizeAgg *next;
    char root[PATH_MAX];
    time_t mtime;
    long mtime_ns;
    unsigned gen;
    int pending;            /* jobs still reporting into this aggregate */
    int cancelled;
    off_t total;
    double posted_at;
};

struct SizeJob {
    SizeJob *next;
    char path[PATH_MAX];
    time_t mtime;
    long mtime_ns;
    unsigned gen;
    SizeAgg *agg;           /* NULL for the job that owns the root folder */
};

static pthread_mutex_t size_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t size_cv = PTHREAD_COND_INITIALIZER;
static SizeJob *size_q_head, *size_q_tail;
static int size_q_len, size_stop, size_started;
static pthread_t size_tid[SIZE_WORKERS];
static SizeAgg *size_aggs;

static int size_gen_ok(unsigned gen)
{
    return atomic_load_explicit(&g_size_gen, memory_order_relaxed) == gen;
}

static int size_stack_push(char ***stack, size_t *n, size_t *cap,
                           const char *path)
{
    if (*n == *cap) {
        size_t ncap = *cap ? *cap * 2 : 32;
        char **grown = realloc(*stack, ncap * sizeof **stack);
        if (!grown) return 0;
        *stack = grown;
        *cap = ncap;
    }
    char *copy = strdup(path);
    if (!copy) return 0;
    (*stack)[(*n)++] = copy;
    return 1;
}

static void size_result_post(const char *path, time_t mtime, long mtime_ns,
                             int state, off_t total, unsigned gen)
{
    ThumbRes *res = calloc(1, sizeof *res);
    if (!res) return;
    snprintf(res->path, sizeof res->path, "%s", path);
    res->mtime = mtime;
    res->mtime_ns = mtime_ns;
    res->gen = gen;
    res->kind = 1;
    res->count = total;
    res->state = state;
    pthread_mutex_lock(&thumb_mu);
    res->next = NULL;
    if (thumb_res_tail) thumb_res_tail->next = res;
    else thumb_res_head = res;
    thumb_res_tail = res;
    unsigned char byte = 1;
    if (thumb_wake[1] >= 0) (void)!write(thumb_wake[1], &byte, 1);
    pthread_mutex_unlock(&thumb_mu);
}

/* Add measured bytes to an aggregate and post a throttled partial total. */
static void size_agg_add(SizeAgg *agg, off_t delta)
{
    if (!agg || delta <= 0) return;
    char root[PATH_MAX];
    time_t mtime = 0;
    long mtime_ns = 0;
    off_t shown = 0;
    unsigned gen = 0;
    int post = 0;

    pthread_mutex_lock(&size_mu);
    agg->total += delta;
    double now = mono_sec();
    if (!agg->cancelled && agg->pending > 0 && agg->total > 0 &&
        now - agg->posted_at >= SIZE_PARTIAL_SEC) {
        agg->posted_at = now;
        snprintf(root, sizeof root, "%s", agg->root);
        mtime = agg->mtime;
        mtime_ns = agg->mtime_ns;
        shown = agg->total;
        gen = agg->gen;
        post = 1;
    }
    pthread_mutex_unlock(&size_mu);
    if (post) size_result_post(root, mtime, mtime_ns, 4, shown, gen);
}

/* Sum regular-file sizes below root.  Directories are opened one at a time
 * and their entries are stat'ed with fstatat(), so a deep path is resolved
 * once per folder instead of once per file; d_type skips the stat entirely
 * for symlinks and special files.  Sets *cancelled when the navigation
 * generation moved on. */
static off_t size_walk(const char *root, unsigned gen, SizeAgg *agg,
                       int *cancelled)
{
    off_t total = 0, reported = 0;
    char **stack = NULL;
    size_t n = 0, cap = 0;
    unsigned ticks = 0;
    double last = mono_sec();

    *cancelled = 0;
    if (!size_stack_push(&stack, &n, &cap, root)) return 0;
    while (n > 0) {
        if (!size_gen_ok(gen)) { *cancelled = 1; break; }
        char *dir = stack[--n];
        int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            DIR *d = fdopendir(dfd);
            if (d) {
                struct dirent *de;
                while ((de = readdir(d)) != NULL) {
                    if (de->d_name[0] == '.' &&
                        (!de->d_name[1] ||
                         (de->d_name[1] == '.' && !de->d_name[2])))
                        continue;
                    if ((++ticks & 511) == 0) {
                        if (!size_gen_ok(gen)) { *cancelled = 1; break; }
                        double now = mono_sec();
                        if (now - last >= SIZE_PARTIAL_SEC) {
                            last = now;
                            size_agg_add(agg, total - reported);
                            reported = total;
                        }
                    }
                    size_t dl = strlen(dir), nl = strlen(de->d_name);
                    if (dl + 1 + nl >= PATH_MAX) continue;
                    char child[PATH_MAX];
                    path_join(child, sizeof child, dir, de->d_name);
                    if (de->d_type == DT_DIR) {
                        size_stack_push(&stack, &n, &cap, child);
                        continue;
                    }
                    if (de->d_type != DT_REG && de->d_type != DT_UNKNOWN)
                        continue;
                    struct stat st;
                    if (fstatat(dirfd(d), de->d_name, &st,
                                AT_SYMLINK_NOFOLLOW) != 0)
                        continue;
                    if (S_ISREG(st.st_mode)) total += st.st_size;
                    else if (S_ISDIR(st.st_mode))
                        size_stack_push(&stack, &n, &cap, child);
                }
                closedir(d);
            } else {
                close(dfd);
            }
        }
        free(dir);
    }
    while (n > 0) free(stack[--n]);
    free(stack);
    if (!*cancelled) size_agg_add(agg, total - reported);
    return total;
}

static int size_enqueue_child(SizeAgg *agg, const char *path, unsigned gen)
{
    SizeJob *j = calloc(1, sizeof *j);
    if (!j) return 0;
    snprintf(j->path, sizeof j->path, "%s", path);
    j->gen = gen;
    j->agg = agg;
    pthread_mutex_lock(&size_mu);
    if (size_stop || size_q_len >= SIZE_QUEUE_MAX) {
        pthread_mutex_unlock(&size_mu);
        free(j);
        return 0;
    }
    agg->pending++;
    j->next = size_q_head;
    size_q_head = j;
    if (!size_q_tail) size_q_tail = j;
    size_q_len++;
    pthread_cond_signal(&size_cv);
    pthread_mutex_unlock(&size_mu);
    return 1;
}

/* Account for one finished job.  The aggregate is freed by the last job and
 * only posts a final result if it was neither cancelled nor superseded. */
static void size_job_report(SizeJob *job, int cancelled)
{
    SizeAgg *agg = job->agg;
    char root[PATH_MAX] = { 0 };
    time_t mtime = 0;
    long mtime_ns = 0;
    off_t total = 0;
    unsigned gen = 0;
    int final = 0;

    pthread_mutex_lock(&size_mu);
    if (agg) {
        if (cancelled) agg->cancelled = 1;
        agg->pending--;
        if (agg->pending == 0) {
            if (!agg->cancelled && size_gen_ok(agg->gen)) {
                snprintf(root, sizeof root, "%s", agg->root);
                mtime = agg->mtime;
                mtime_ns = agg->mtime_ns;
                total = agg->total;
                gen = agg->gen;
                final = 1;
            }
            SizeAgg **pp = &size_aggs;
            while (*pp && *pp != agg) pp = &(*pp)->next;
            if (*pp) *pp = agg->next;
            free(agg);
        }
    }
    pthread_mutex_unlock(&size_mu);
    if (final) size_result_post(root, mtime, mtime_ns, 1, total, gen);
    free(job);
}

/* First job for a folder: read its top level, sum the files directly inside
 * it and hand every subfolder to the pool so the tree is measured in
 * parallel. */
static void size_root_job(SizeJob *job)
{
    int dfd = open(job->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        if (size_gen_ok(job->gen))
            size_result_post(job->path, job->mtime, job->mtime_ns, 2, 0,
                             job->gen);
        free(job);
        return;
    }
    DIR *d = fdopendir(dfd);
    if (!d) {
        close(dfd);
        if (size_gen_ok(job->gen))
            size_result_post(job->path, job->mtime, job->mtime_ns, 2, 0,
                             job->gen);
        free(job);
        return;
    }
    SizeAgg *agg = calloc(1, sizeof *agg);
    if (!agg) {
        closedir(d);
        int cancelled = 0;
        off_t total = size_walk(job->path, job->gen, NULL, &cancelled);
        if (!cancelled && size_gen_ok(job->gen))
            size_result_post(job->path, job->mtime, job->mtime_ns, 1, total,
                             job->gen);
        free(job);
        return;
    }
    snprintf(agg->root, sizeof agg->root, "%s", job->path);
    agg->mtime = job->mtime;
    agg->mtime_ns = job->mtime_ns;
    agg->gen = job->gen;
    agg->pending = 1;       /* this job still owes its own report */
    agg->posted_at = mono_sec();
    pthread_mutex_lock(&size_mu);
    agg->next = size_aggs;
    size_aggs = agg;
    pthread_mutex_unlock(&size_mu);

    off_t direct = 0;
    int cancelled = 0;
    unsigned ticks = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.' &&
            (!de->d_name[1] || (de->d_name[1] == '.' && !de->d_name[2])))
            continue;
        if ((++ticks & 511) == 0 && !size_gen_ok(job->gen)) {
            cancelled = 1;
            break;
        }
        size_t pl = strlen(job->path), nl = strlen(de->d_name);
        if (pl + 1 + nl >= PATH_MAX) continue;
        char child[PATH_MAX];
        path_join(child, sizeof child, job->path, de->d_name);
        if (de->d_type == DT_DIR) {
            if (!size_enqueue_child(agg, child, job->gen)) {
                int sub_cancelled = 0;
                size_walk(child, job->gen, agg, &sub_cancelled);
                if (sub_cancelled) cancelled = 1;
            }
            continue;
        }
        if (de->d_type != DT_REG && de->d_type != DT_UNKNOWN)
            continue;
        struct stat st;
        if (fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
            continue;
        if (S_ISREG(st.st_mode)) direct += st.st_size;
        else if (S_ISDIR(st.st_mode)) {
            if (!size_enqueue_child(agg, child, job->gen)) {
                int sub_cancelled = 0;
                size_walk(child, job->gen, agg, &sub_cancelled);
                if (sub_cancelled) cancelled = 1;
            }
        }
    }
    closedir(d);
    size_agg_add(agg, direct);
    job->agg = agg;
    size_job_report(job, cancelled);
}

static void *size_worker(void *unused)
{
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&size_mu);
        while (!size_q_head && !size_stop)
            pthread_cond_wait(&size_cv, &size_mu);
        if (!size_q_head) { pthread_mutex_unlock(&size_mu); break; }
        SizeJob *job = size_q_head;
        size_q_head = job->next;
        if (!size_q_head) size_q_tail = NULL;
        size_q_len--;
        int stopping = size_stop;
        pthread_mutex_unlock(&size_mu);

        if (stopping || !size_gen_ok(job->gen)) {
            size_job_report(job, 1);
        } else if (job->agg) {
            int cancelled = 0;
            size_walk(job->path, job->gen, job->agg, &cancelled);
            size_job_report(job, cancelled);
        } else {
            size_root_job(job);
        }
    }
    return NULL;
}

static int size_submit(const char *path, time_t mtime, long mtime_ns,
                       unsigned gen)
{
    if (!size_started) return 0;
    SizeJob *j = calloc(1, sizeof *j);
    if (!j) return 0;
    snprintf(j->path, sizeof j->path, "%s", path);
    j->mtime = mtime;
    j->mtime_ns = mtime_ns;
    j->gen = gen;
    pthread_mutex_lock(&size_mu);
    if (size_stop || size_q_len >= SIZE_QUEUE_MAX) {
        pthread_mutex_unlock(&size_mu);
        free(j);
        return 0;
    }
    j->next = size_q_head;
    size_q_head = j;
    if (!size_q_tail) size_q_tail = j;
    size_q_len++;
    pthread_cond_signal(&size_cv);
    pthread_mutex_unlock(&size_mu);
    return 1;
}

static void size_start(void)
{
    for (unsigned i = 0; i < sizeof size_tid / sizeof size_tid[0]; i++)
        if (pthread_create(&size_tid[i], NULL, size_worker, NULL) == 0)
            size_started++;
}

static void size_stop_workers(void)
{
    if (!size_started) return;
    pthread_mutex_lock(&size_mu);
    size_stop = 1;
    pthread_cond_broadcast(&size_cv);
    pthread_mutex_unlock(&size_mu);
    atomic_fetch_add_explicit(&g_size_gen, 1, memory_order_relaxed);
    for (int i = 0; i < size_started; i++)
        pthread_join(size_tid[i], NULL);
    size_started = 0;

    pthread_mutex_lock(&size_mu);
    while (size_q_head) {
        SizeJob *j = size_q_head;
        size_q_head = j->next;
        free(j);
    }
    size_q_tail = NULL;
    size_q_len = 0;
    while (size_aggs) {
        SizeAgg *agg = size_aggs;
        size_aggs = agg->next;
        free(agg);
    }
    pthread_mutex_unlock(&size_mu);
}

static void *thumb_worker(void *unused)
{
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&thumb_mu);
        while (!thumb_q_head && !thumb_stop)
            pthread_cond_wait(&thumb_cv, &thumb_mu);
        ThumbReq *r = thumb_q_head;
        if (!r) { pthread_mutex_unlock(&thumb_mu); break; }
        thumb_q_head = r->next;
        if (thumb_q_head) thumb_q_head->prev = NULL;
        else thumb_q_tail = NULL;
        thumb_q_len--;
        pthread_mutex_unlock(&thumb_mu);

        cairo_surface_t *sf = NULL;
        if (atomic_load_explicit(&g_thumb_gen,
                                 memory_order_relaxed) == r->gen) {
            sf = thumb_cache_load(r->path, r->mtime, r->size, r->px);
            if (!sf) {
                sf = thumb_render(r->path, r->px);
                if (sf) thumb_cache_save(r->path, r->mtime, r->size, r->px, sf);
            }
        }

        ThumbRes *res = calloc(1, sizeof *res);
        if (res) {
            snprintf(res->path, sizeof res->path, "%s", r->path);
            res->mtime = r->mtime;
            res->size = r->size;
            res->px = r->px;
            res->gen = r->gen;
            res->sf = sf;
            pthread_mutex_lock(&thumb_mu);
            res->next = NULL;
            if (thumb_res_tail) thumb_res_tail->next = res;
            else thumb_res_head = res;
            thumb_res_tail = res;
            unsigned char byte = 1;
            if (thumb_wake[1] >= 0) (void)!write(thumb_wake[1], &byte, 1);
            pthread_mutex_unlock(&thumb_mu);
        } else if (sf) {
            cairo_surface_destroy(sf);
        }
        free(r);
    }
    return NULL;
}

static void thumb_start(void)
{
    thumb_cache_init();
    if (pipe2(thumb_wake, O_CLOEXEC | O_NONBLOCK) != 0) {
        thumb_wake[0] = thumb_wake[1] = -1;
        return;
    }
    for (unsigned i = 0; i < sizeof thumb_tid / sizeof thumb_tid[0]; i++)
        if (pthread_create(&thumb_tid[i], NULL, thumb_worker, NULL) == 0)
            thumb_started++;
    if (!thumb_started) {
        close(thumb_wake[0]);
        close(thumb_wake[1]);
        thumb_wake[0] = thumb_wake[1] = -1;
        return;
    }
    size_start();
}

static void thumb_stop_worker(void)
{
    size_stop_workers();
    if (!thumb_started) return;
    pthread_mutex_lock(&thumb_mu);
    thumb_stop = 1;
    pthread_cond_broadcast(&thumb_cv);
    pthread_mutex_unlock(&thumb_mu);
    for (int i = 0; i < thumb_started; i++)
        pthread_join(thumb_tid[i], NULL);
    thumb_started = 0;

    pthread_mutex_lock(&thumb_mu);
    while (thumb_q_head) {
        ThumbReq *r = thumb_q_head;
        thumb_q_head = r->next;
        free(r);
    }
    thumb_q_tail = NULL;
    thumb_q_len = 0;
    while (thumb_res_head) {
        ThumbRes *r = thumb_res_head;
        thumb_res_head = r->next;
        if (r->sf) cairo_surface_destroy(r->sf);
        free(r);
    }
    thumb_res_tail = NULL;
    pthread_mutex_unlock(&thumb_mu);

    if (thumb_wake[0] >= 0) close(thumb_wake[0]);
    if (thumb_wake[1] >= 0) close(thumb_wake[1]);
    thumb_wake[0] = thumb_wake[1] = -1;
}

static void thumb_wake_drain(void)
{
    wake_pipe_drain(thumb_wake[0]);
}

/* Failed previews are retried with exponential backoff (in paint frames, so
 * hidden entries cost nothing) instead of being cached as permanent blanks. */
static unsigned long long thumb_retry_delay(unsigned retries)
{
    unsigned shift = retries < 7 ? retries : 7;
    return 4ULL << shift;
}

static int thumb_collect(App *a)
{
    int applied = 0, counts_changed = 0;
    unsigned gen = atomic_load_explicit(&g_thumb_gen, memory_order_relaxed);
    unsigned long long frame = a->thumb_frame ? a->thumb_frame : 1;
    for (;;) {
        pthread_mutex_lock(&thumb_mu);
        ThumbRes *r = thumb_res_head;
        if (r) {
            thumb_res_head = r->next;
            if (!thumb_res_head) thumb_res_tail = NULL;
        }
        pthread_mutex_unlock(&thumb_mu);
        if (!r) break;

        if (r->kind == 1) {
            if (r->gen != atomic_load_explicit(&g_size_gen,
                                               memory_order_relaxed))
                goto next_result;
            Entry fake;
            memset(&fake, 0, sizeof fake);
            snprintf(fake.path, sizeof fake.path, "%s", r->path);
            fake.mtime = r->mtime;
            fake.mtime_ns = r->mtime_ns;
            fake.size = r->count;
            fake.count_state = (unsigned char)r->state;
            count_cache_store(a, &fake);
            Entry *src = a->search_active ? a->search_ents : a->dir_ents;
            int nsrc = a->search_active ? a->n_search : a->n_dir;
            for (int i = 0; i < a->n_ents; i++) {
                Entry *e = &a->ents[i];
                if ((e->count_state != 3 && e->count_state != 4) ||
                    e->mtime != r->mtime || e->mtime_ns != r->mtime_ns ||
                    strcmp(e->path, r->path))
                    continue;
                e->size = r->count;
                e->count_state = (unsigned char)r->state;
                applied = 1;
                if (r->state != 4) counts_changed = 1;
            }
            /* Keep the snapshot in step so the next search rebuild does not
             * throw the size away and queue the same worker job again. */
            for (int i = 0; i < nsrc; i++) {
                Entry *e = &src[i];
                if ((e->count_state != 3 && e->count_state != 4) ||
                    e->mtime != r->mtime || e->mtime_ns != r->mtime_ns ||
                    strcmp(e->path, r->path))
                    continue;
                e->size = r->count;
                e->count_state = (unsigned char)r->state;
            }
        } else if (r->gen == gen) {
            for (int i = 0; i < THUMB_CACHE_MAX; i++) {
                ThumbEnt *t = &a->thumbs[i];
                if (t->state != 1 || t->gen != r->gen || t->px != r->px ||
                    t->mtime != r->mtime || t->size != r->size ||
                    strcmp(t->path, r->path))
                    continue;
                t->sf = r->sf;
                r->sf = NULL;
                t->failed = !t->sf;
                if (t->failed) {
                    t->retries++;
                    t->retry_frame = frame + thumb_retry_delay(t->retries);
                } else {
                    t->retries = 0;
                    t->retry_frame = 0;
                }
                t->state = 2;
                t->used = ++a->thumb_clock;
                applied = 1;
                break;
            }
        }
next_result:
        if (r->sf) cairo_surface_destroy(r->sf);
        free(r);
    }
    if (counts_changed && a->sort_by == SORT_SIZE && a->n_ents > 1) {
        char sel_path[PATH_MAX] = { 0 };
        if (a->sel >= 0 && a->sel < a->n_ents)
            snprintf(sel_path, sizeof sel_path, "%s", a->ents[a->sel].path);
        Entry *src = a->search_active ? a->search_ents : a->dir_ents;
        int nsrc = a->search_active ? a->n_search : a->n_dir;
        if (nsrc > 1) qsort(src, (size_t)nsrc, sizeof *src, entry_cmp);
        qsort(a->ents, (size_t)a->n_ents, sizeof *a->ents, entry_cmp);
        if (sel_path[0])
            for (int i = 0; i < a->n_ents; i++)
                if (!strcmp(a->ents[i].path, sel_path)) {
                    a->sel = a->anchor = i;
                    break;
                }
    }
    if (applied) a->dirty = 1;
    return applied;
}

static cairo_surface_t *thumbnail_get(App *a, Entry *e, double logical)
{
    if (!e || !thumb_started) return NULL;
    /* "application-x-cd-image" is a disc image, not a picture: don't feed
       .iso files to ffmpeg. */
    if (strstr(e->icon, "cd-image") || strstr(e->name, ".iso"))
        return NULL;
    if (!(strstr(e->icon, "image") || strstr(e->icon, "video") ||
          strstr(e->icon, "pdf")))
        return NULL;

    int px = (int)ceil(logical * (double)a->scale);
    if (px < 16) px = 16;
    if (px > 256) px = 256;
    unsigned gen = atomic_load_explicit(&g_thumb_gen, memory_order_relaxed);
    unsigned long long frame = a->thumb_frame ? a->thumb_frame : 1;

    for (int i = 0; i < THUMB_CACHE_MAX; i++) {
        ThumbEnt *t = &a->thumbs[i];
        if (t->state == 2 && t->px == px && t->mtime == e->mtime &&
            t->size == e->size && !strcmp(t->path, e->path)) {
            t->used = ++a->thumb_clock;
            t->seen = frame;
            if (t->failed && frame >= t->retry_frame) {
                t->state = 1;
                t->gen = gen;
                t->failed = 0;
                if (t->sf) {
                    cairo_surface_destroy(t->sf);
                    t->sf = NULL;
                }
                if (!thumb_submit(t->path, t->mtime, t->size, px, gen)) {
                    t->state = 2;
                    t->failed = 1;
                    t->retries++;
                    t->retry_frame = frame + thumb_retry_delay(t->retries);
                }
                return NULL;
            }
            return t->sf;
        }
    }
    for (int i = 0; i < THUMB_CACHE_MAX; i++) {
        ThumbEnt *t = &a->thumbs[i];
        if (t->state == 1 && t->gen == gen && t->px == px &&
            t->mtime == e->mtime && t->size == e->size &&
            !strcmp(t->path, e->path)) {
            t->seen = frame;
            return NULL; /* already queued; draw the fallback icon for now */
        }
    }

    /* Prefer an empty slot, then a request left over from an old directory,
     * then a finished thumbnail that is not visible in this paint. */
    int slot = -1;
    for (int i = 0; i < THUMB_CACHE_MAX; i++) {
        ThumbEnt *t = &a->thumbs[i];
        if (t->state == 0 || (t->state == 1 && t->gen != gen)) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (int i = 0; i < THUMB_CACHE_MAX; i++) {
            ThumbEnt *t = &a->thumbs[i];
            if (t->state != 2 || t->seen == frame) continue;
            if (slot < 0 || t->used < a->thumbs[slot].used) slot = i;
        }
    }
    /* Everything in the cache is on screen.  Turn over only a few slots per
     * paint, and never evict a queued request before its result arrives.
     * Otherwise a folder with more images than cache slots flips wholesale
     * between thumbnails and fallback icons on every frame. */
    if (slot < 0 && a->thumb_queued_this_frame < THUMB_NEW_PER_FRAME) {
        for (int i = 0; i < THUMB_CACHE_MAX; i++) {
            ThumbEnt *t = &a->thumbs[i];
            if (t->state != 2) continue;
            if (slot < 0 || t->used < a->thumbs[slot].used) slot = i;
        }
        if (slot >= 0) a->thumb_queued_this_frame++;
    }
    if (slot < 0) return NULL;

    ThumbEnt *t = &a->thumbs[slot];
    if (t->sf) cairo_surface_destroy(t->sf);
    snprintf(t->path, sizeof t->path, "%s", e->path);
    t->mtime = e->mtime;
    t->size = e->size;
    t->px = px;
    t->gen = gen;
    t->state = 1;
    t->failed = 0;
    t->retries = 0;
    t->retry_frame = 0;
    t->sf = NULL;
    t->used = ++a->thumb_clock;
    t->seen = frame;
    if (!thumb_submit(t->path, t->mtime, t->size, px, gen)) t->state = 0;
    return NULL;
}

static void icon_draw_surface(cairo_t *cr, cairo_surface_t *sf,
                              double size, double x, double y)
{
    if (!sf) return;
    int iw = cairo_image_surface_get_width(sf);
    int ih = cairo_image_surface_get_height(sf);
    if (iw <= 0 || ih <= 0) return;
    double side = (double)(iw > ih ? iw : ih);
    double w = (double)iw / side;
    double h = (double)ih / side;
    cairo_save(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, size / side, size / side);
    cairo_translate(cr, -(1.0 - w) * side / 2.0, -(1.0 - h) * side / 2.0);
    cairo_set_source_surface(cr, sf, 0, 0);
    /* Icons are cached at their exact device size; nearest keeps the hard
       edges from being blurred again when they are blitted. */
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
    cairo_paint(cr);
    cairo_restore(cr);
}

static void icon_draw(App *a, cairo_t *cr, const char *name,
                       double size, double x, double y)
{
    icon_draw_surface(cr, icon_get(a, name, size, 0), size, x, y);
}

static void icon_draw_big(App *a, cairo_t *cr, const char *name,
                          double size, double x, double y)
{
    icon_draw_surface(cr, icon_get(a, name, size, 1), size, x, y);
}

/* Thumbnails use the same visual band as the folder/file glyphs. */
static void thumbnail_draw(cairo_t *cr, cairo_surface_t *sf,
                           double size, double x, double y)
{
    if (!sf) return;
    int iw = cairo_image_surface_get_width(sf);
    int ih = cairo_image_surface_get_height(sf);
    if (iw <= 0 || ih <= 0) return;

    double band_h = size * ICON_BODY_H / 48.0;
    double scale = band_h / (double)ih;
    double dw = (double)iw * scale;
    if (dw > size) { scale = size / (double)iw; dw = size; }
    double dh = (double)ih * scale;
    double top = y + size * ICON_BODY_TOP / 48.0;

    cairo_save(cr);
    cairo_translate(cr, x + (size - dw) / 2.0, top + (band_h - dh) / 2.0);
    cairo_scale(cr, scale, scale);
    cairo_set_source_surface(cr, sf, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_paint(cr);
    cairo_restore(cr);
}

/* Draw the animated drop-target folder directly instead of a cached icon. */
static void icon_open_folder_draw(App *a, cairo_t *cr, Entry *e,
                                  double size, double x, double y, double open,
                                  int big)
{
    cairo_save(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, size / 48.0, size / 48.0);
    int kind = icon_kind(e->icon);
    if (big) {
        big_icon_folder_open(cr, open);
        big_icon_glyph(cr, kind);
    } else {
        icon_folder_body_open(cr, open);
        if (kind == ICO_HOME) icon_home_glyph(cr);
        else if (kind == ICO_DESKTOP) icon_desktop_glyph(cr);
        else if (kind == ICO_DOWNLOADS) icon_downloads_glyph(cr);
        else if (kind == ICO_FOLDER_LINK) icon_link_badge(cr);
    }
    cairo_restore(cr);
    (void)a;
}

static void icon_draw_entry(App *a, cairo_t *cr, Entry *e,
                            double size, double x, double y, int big)
{
    double open = e->is_dir ? dnd_folder_open_amount(a, e->path) : 0.0;
    if (open > 0.0) {
        icon_open_folder_draw(a, cr, e, size, x, y, open, big);
        return;
    }

    cairo_surface_t *thumb = thumbnail_get(a, e, size);
    if (thumb) {
        thumbnail_draw(cr, thumb, size, x, y);
        return;
    }
    if (big) icon_draw_big(a, cr, e->icon, size, x, y);
    else icon_draw(a, cr, e->icon, size, x, y);
}

static void draw_toolbar(App *a, cairo_t *cr)
{
    /* No opaque panel fill: the window-wide background gradient continues
     * through the toolbar. Only the bottom hairline separates the two. */

    struct { int x; const char *icon; int id; double size; } btns[] = {
        { 12, "go-previous-symbolic", A_GO_BACK, 17.0 },
        { 50, "go-next-symbolic", A_GO_FORWARD, 17.0 },
        { 88, "menu-symbolic", A_MENU, 20.0 },
    };
    for (unsigned i = 0; i < sizeof btns / sizeof btns[0]; i++) {
        double sz = btns[i].size;
        rounded_rect(cr, btns[i].x, 12, 30, 30, 7);
        rgba(cr, C_FG, a->hover_btn == (int)i ? 0.10 : 0.04);
        cairo_fill(cr);
        icon_draw(a, cr, btns[i].icon, sz,
                  btns[i].x + (30.0 - sz) / 2.0, 12.0 + (30.0 - sz) / 2.0);
        (void)btns[i].id;
    }

    double px = 132.0, pw = a->WIN_W - px - 248.0;
    if (pw < 120.0) pw = 120.0;
    ui_card_fill(cr, px, 12, pw, 31, 8);
    icon_draw(a, cr, "folder", 15.0, px + 9.0, 20.0);
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s", a->editing_path ? a->path_edit : a->cwd);
    ui_ellipsize(cr, path, sizeof path, 12, 400, pw - 58.0);
    /* Folder icon ends ~33px down; shift text so its ink bottom matches. */
    text_draw(cr, path, 12, 400, C_FG, 0.92, px + 32.0, 22.0,
              ALIGN_LEFT, 0.0);
    if (a->editing_path && a->caret_on)
        caret_draw(cr, a->path_edit, a->path_cursor, 12, 400,
                   px + 32.0, 18.0, 38.0, pw - 58.0);

    double vx = a->WIN_W - 156.0;       /* fixed anchor for view buttons */
    int list_on = a->view == VIEW_LIST || a->view == VIEW_DETAILS;
    double tx = vx - 76.0, gx = vx - 40.0;
    if (a->search_active || a->searching) {
        /* The old list-button slot becomes a spinner while the worker scans. */
        if (a->search_pending) {
            rounded_rect(cr, tx, 12, 30, 30, 7);
            rgba(cr, C_ACCENT, 0.07);
            cairo_fill(cr);

            double cx = tx + 15.0, cy = 27.0, r = 7.5;
            double phase = fmod(mono_sec() * SEARCH_SPIN_RPS, 1.0) * 2.0 * M_PI;
            cairo_save(cr);
            cairo_set_line_width(cr, 2.0);
            cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
            rgba(cr, C_ACCENT, 0.14);
            cairo_arc(cr, cx, cy, r, 0.0, 2.0 * M_PI);
            cairo_stroke(cr);
            rgba(cr, C_ACCENT, 0.95);
            cairo_arc(cr, cx, cy, r, phase, phase + 1.7);
            cairo_stroke(cr);
            rgba(cr, C_ACCENT, 0.35);
            cairo_arc(cr, cx, cy, r, phase + 2.2, phase + 2.9);
            cairo_stroke(cr);
            cairo_restore(cr);
        }
        /* The remaining slot is the X cancel button. */
        rounded_rect(cr, gx, 12, 30, 30, 7);
        rgba(cr, C_ACCENT, a->hover_btn == 5 ? 0.22 : 0.08);
        cairo_fill(cr);
        rgba(cr, C_FG, 0.88);
        cairo_set_line_width(cr, 1.4);
        cairo_move_to(cr, gx + 11.0, 23.0);
        cairo_line_to(cr, gx + 19.0, 31.0);
        cairo_move_to(cr, gx + 19.0, 23.0);
        cairo_line_to(cr, gx + 11.0, 31.0);
        cairo_stroke(cr);
    } else {
        rounded_rect(cr, tx, 12, 30, 30, 7);
        rgba(cr, C_ACCENT, list_on ? 0.20 : 0.05);
        cairo_fill(cr);
        icon_draw(a, cr, "view-list", 16.0, tx + 7.0, 19.0);
        rounded_rect(cr, gx, 12, 30, 30, 7);
        rgba(cr, C_ACCENT, !list_on ? 0.20 : 0.05);
        cairo_fill(cr);
        icon_draw(a, cr, "view-grid", 16.0, gx + 7.0, 19.0);
    }

    /* The box keeps its fixed width; only the search indicator is dropped
     * while typing, giving the text a little more room. */
    int search_text = a->searching || a->search[0];
    double bw = 144.0;
    double bx = vx;
    double text_x = search_text ? bx + 10.0 : bx + 30.0;
    double text_w = search_text ? bw - 20.0 : bw - 40.0;
    a->search_box_x = bx;
    a->search_box_w = bw;

    ui_card_fill(cr, bx, 12, bw, 31, 8);
    if (a->searching) {
        rgba(cr, C_ACCENT, 0.55);
        cairo_set_line_width(cr, 1.0);
        rounded_rect(cr, bx + 0.5, 12.5, bw - 1.0, 30.0, 7.5);
        cairo_stroke(cr);
    }
    if (search_text) {
        char query[128];
        snprintf(query, sizeof query, "%s", a->search);
        ui_ellipsize(cr, query, sizeof query, 12, 400, text_w);
        text_draw(cr, query, 12, 400, C_FG, 0.95,
                  text_x, 22.0, ALIGN_LEFT, 0.0);
        if (a->searching && a->caret_on)
            caret_draw(cr, a->search, a->search_cursor, 12, 400,
                       text_x, 18.5, 35.5, text_w);
    } else {
        icon_draw(a, cr, "system-search-symbolic", 14.0, bx + 9.0, 20.5);
        text_draw(cr, "Search", 12, 400, C_FAINT, 0.9,
                  text_x, 22.0, ALIGN_LEFT, 0.0);
    }

    rgba(cr, C_FG, 0.06);
    cairo_set_line_width(cr, 1.0);
    cairo_move_to(cr, 0, TOOLBAR_H - 0.5);
    cairo_line_to(cr, a->WIN_W, TOOLBAR_H - 0.5);
    cairo_stroke(cr);
}

/* Hover overlay for one sidebar row. Kept deliberately subtle so selected
 * rows still read as selected; drive rows also get a small accent rail. */
static void side_hover_paint(cairo_t *cr, double y, double h, float hv,
                             int drive)
{
    if (hv <= 0.004f) return;
    double t = hv;
    rgba(cr, C_FG, 0.035 * t);
    rounded_rect(cr, 7.0, y - 3.0, SIDEBAR_W - 14.0, h, 6.0);
    cairo_fill(cr);
    rgba(cr, C_ACCENT, 0.11 * t);
    rounded_rect(cr, 7.0, y - 3.0, SIDEBAR_W - 14.0, h, 6.0);
    cairo_fill(cr);
    if (drive) {
        rgba(cr, C_ACCENT, 0.80 * t);
        rounded_rect(cr, 7.0, y + 1.0, 2.5, h - 8.0, 1.25);
        cairo_fill(cr);
    }
}

static void draw_sidebar(App *a, cairo_t *cr)
{
    double h = a->WIN_H - TOOLBAR_H - STATUS_H;
    cairo_rectangle(cr, 0, TOOLBAR_H, SIDEBAR_W, h);
    rgba(cr, C_SIDEBAR, 1.0);
    cairo_fill(cr);
    rgba(cr, C_FG, 0.06);
    cairo_set_line_width(cr, 1.0);
    cairo_move_to(cr, SIDEBAR_W - 0.5, TOOLBAR_H);
    cairo_line_to(cr, SIDEBAR_W - 0.5, a->WIN_H - STATUS_H);
    cairo_stroke(cr);

    glow_ensure();
    cairo_save(cr);
    cairo_rectangle(cr, 0, TOOLBAR_H, SIDEBAR_W - 1, h);
    cairo_clip(cr);
    glow_paint(cr, g_sidebar_glow, 36.0, TOOLBAR_H + 30.0, 260.0);
    cairo_restore(cr);

    cairo_save(cr);
    cairo_rectangle(cr, 0, TOOLBAR_H, SIDEBAR_W - 1, h);
    cairo_clip(cr);

    int y = TOOLBAR_H + 12 - a->sidebar_scroll;
    text_draw(cr, "QUICK ACCESS", 10, 700, C_FAINT, 0.85,
              18.0, y, ALIGN_LEFT, 1.4);
    y += 22;
    char favorites[24][PATH_MAX];
    int nf = 0;
    for (int i = 0; i < a->n_favorites && nf < 24; i++)
        snprintf(favorites[nf++], PATH_MAX, "%s", a->favorites[i]);
    const char *home = getenv("HOME");
    char places[8][PATH_MAX];
    int np = quick_access_places(places);
    for (int i = 0; i < nf; i++, y += 28) {
        int sel = !strcmp(a->cwd, favorites[i]);
        float hv = a->side_hov[i];
        if (sel) selected_box(cr, 7.0, y - 3.0, SIDEBAR_W - 14.0, 26.0);
        side_hover_paint(cr, y, 26.0, hv, 0);
        icon_draw(a, cr, place_icon(favorites[i]), 17.0, 14.0, y);
        char label[200];
        snprintf(label, sizeof label, "%s", base_name(favorites[i]));
        ui_ellipsize(cr, label, sizeof label, 12, 400, SIDEBAR_W - 56.0);
        /* 12px text ink ends 11px below its origin; 17px icons end ~15px
         * below the row origin. Offset by 4 to align their bottoms. */
        text_draw(cr, label, 12, 400, sel ? C_ACCENT : C_FG, 0.94 + 0.06 * hv,
                  38.0, y + 4.0, ALIGN_LEFT, 0.0);
    }
    for (int i = 0; i < np; i++, y += 28) {
        int sel = !strcmp(a->cwd, places[i]);
        float hv = a->side_hov[nf + i];
        if (sel) selected_box(cr, 7.0, y - 3.0, SIDEBAR_W - 14.0, 26.0);
        side_hover_paint(cr, y, 26.0, hv, 0);
        icon_draw(a, cr, place_icon(places[i]), 17.0, 14.0, y);
        char label[128];
        snprintf(label, sizeof label, "%s", base_name(places[i]));
        if (home && !strcmp(places[i], home))
            snprintf(label, sizeof label, "Home");
        if (path_is_trash(places[i]))
            snprintf(label, sizeof label, "Trash");
        ui_ellipsize(cr, label, sizeof label, 12, 400, SIDEBAR_W - 56.0);
        text_draw(cr, label, 12, 400, sel ? C_ACCENT : C_FG, 0.94 + 0.06 * hv,
                  38.0, y + 4.0, ALIGN_LEFT, 0.0);
    }
    y += 12;
    text_draw(cr, "DRIVES", 10, 700, C_FAINT, 0.85,
              18.0, y, ALIGN_LEFT, 1.4);
    y += 18;
    a->drives_y0 = y;
    for (int i = 0; i < a->n_drives; i++, y += 40) {
        Drive *d = &a->drives[i];
        int sel = a->sidebar_drive == i;
        float hv = a->side_hov[SIDE_HOV_DRIVE + i];
        float av = sel ? 1.0f : 0.0f;
        /* Swapped treatments: the solid accent fill is now the hover state,
         * while the layered fill, accent rail and lighter text mark the
         * active/selected drive. */
        if (hv > 0.004f) {
            rgba(cr, C_ACCENT, 0.16 * hv);
            rounded_rect(cr, 7.0, y - 3.0, SIDEBAR_W - 14.0, 38.0, 6.0);
            cairo_fill(cr);
        }
        side_hover_paint(cr, y, 38.0, av, 1);
        icon_draw(a, cr, d->icon, 19.0, 14.0, y + 1.0);
        char label[160];
        snprintf(label, sizeof label, "%s", d->label[0] ? d->label : d->dev);
        ui_ellipsize(cr, label, sizeof label, 11, 400, SIDEBAR_W - 52.0);
        text_draw(cr, label, 11, 400,
                  d->mounted || av > 0.35f ? C_FG : C_DIM,
                  0.95 + 0.05 * av, 40.0, y, ALIGN_LEFT, 0.0);
        char sub[200];
        if (d->mounted) snprintf(sub, sizeof sub, "%s", d->mount);
        else snprintf(sub, sizeof sub, "%s · not mounted", d->size);
        ui_ellipsize(cr, sub, sizeof sub, 9, 400, SIDEBAR_W - 52.0);
        text_draw(cr, sub, 9, 400,
                  d->mounted ? C_GREEN : (av > 0.35f ? C_DIM : C_FAINT),
                  0.85 + 0.10 * av, 40.0, y + 13.0, ALIGN_LEFT, 0.0);
        rgba(cr, C_FG, 0.07);
        rounded_rect(cr, 40.0, y + 27.0, SIDEBAR_W - 58.0, 3.0, 1.5);
        cairo_fill(cr);
        if (d->mounted && d->used > 0.0) {
            rgba(cr, d->used > 0.9 ? C_ACCENT : C_GREEN, 0.85);
            rounded_rect(cr, 40.0, y + 27.0,
                         (SIDEBAR_W - 58.0) * d->used, 3.0, 1.5);
            cairo_fill(cr);
        }
    }
    cairo_restore(cr);
}

typedef struct {
    double x0, y0, tw, th;
    int cols, rows;
} IconGrid;

static double file_top_y(App *a)
{
    if (a->view == VIEW_ICONS || a->view == VIEW_TILES)
        return TOOLBAR_H;
    return TOOLBAR_H + COLHEAD_H;
}

/* Search results get a taller two-line row; all list geometry goes through
 * this so hover, hit-testing, scrolling and the scrollbar stay in step. */
static double list_row_h(App *a)
{
    return a->search_active ? SEARCH_ROW_H : ROW_H;
}

/* List rows and search result cards stop short of the same scrollbar gutter.
 * Highlights, separators and the selection lap share these rectangles, and
 * scrollbar_geom() uses the same x position so nothing touches the thumb. */
static double file_scrollbar_x(App *a)
{
    return a->WIN_W - SCROLLBAR_W - SCROLLBAR_RIGHT_PAD;
}

static void list_row_card(App *a, double x0, double y,
                          double *rx, double *ry, double *rw, double *rh,
                          double *rr)
{
    *rx = x0 + 7.0;
    *ry = y + 1.0;
    *rw = file_scrollbar_x(a) - SEARCH_SCROLL_GUTTER - *rx;
    *rh = 26.0;
    *rr = 6.0;
}

static void search_row_card(App *a, double x0, double y,
                            double *rx, double *ry, double *rw, double *rh)
{
    *rx = x0 + 8.0;
    *ry = y + 3.0;
    *rw = file_scrollbar_x(a) - SEARCH_SCROLL_GUTTER - *rx;
    *rh = list_row_h(a) - 6.0;
}

/* Highlight cards sit inside their grid cell so the gap between icons is
 * real background: left clicks and drops there act on the folder instead of
 * selecting or dragging an icon.  Drawing, hit-testing and rubber-band
 * selection all use this one rectangle. */
static void icon_sel_rect(const IconGrid *g, double cell_x, double cell_y,
                          double *rx, double *ry, double *rw, double *rh)
{
    *rx = cell_x + 12.0;
    *ry = cell_y + 6.0;
    *rw = g->tw - 24.0;
    *rh = g->th - 16.0;
}

static void icon_grid(App *a, IconGrid *g)
{
    double margin = a->view == VIEW_TILES ? 8.0 : 10.0;
    double pref_w = a->view == VIEW_TILES ? 136.0 : 104.0;
    double pref_h = a->view == VIEW_TILES ? 112.0 : 104.0;
    double top = file_top_y(a);
    double avail_w = a->WIN_W - SIDEBAR_W - margin * 2.0;
    double avail_h = a->WIN_H - STATUS_H - top - margin * 2.0;

    /* Nemo-style snap: whole cells that exactly fill the current view. */
    if (avail_w < pref_w) avail_w = pref_w;
    if (avail_h < pref_h) avail_h = pref_h;
    g->cols = (int)(avail_w / pref_w);
    g->rows = (int)(avail_h / pref_h);
    if (g->cols < 1) g->cols = 1;
    if (g->rows < 1) g->rows = 1;
    g->tw = avail_w / (double)g->cols;
    g->th = avail_h / (double)g->rows;
    g->x0 = SIDEBAR_W + margin;
    g->y0 = top + margin;
}

/* Scrolling is row-aligned so a resized grid never shows a partial row. */
static int icon_scroll_max(App *a, const IconGrid *g)
{
    int last_row = a->n_ents > 0 ? (a->n_ents - 1) / g->cols : 0;
    int max_row = last_row - g->rows + 1;
    if (max_row < 0) max_row = 0;
    return max_row * g->cols;
}

static int list_scroll_max(App *a)
{
    /* Only count rows that fit completely. Adding one here let the last row
     * land past the clip bottom at maximum scroll, so it was cut off with no
     * way to scroll it fully into view. */
    int visible = (int)((a->WIN_H - file_top_y(a) - STATUS_H) /
                        list_row_h(a));
    if (visible < 1) visible = 1;
    int max = a->n_ents - visible;
    return max > 0 ? max : 0;
}

static int view_scroll_max(App *a)
{
    if (a->view == VIEW_ICONS || a->view == VIEW_TILES) {
        IconGrid g;
        icon_grid(a, &g);
        return icon_scroll_max(a, &g);
    }
    return list_scroll_max(a);
}

/* Scrollbar geometry, shared by drawing and hit-testing so the thumb always
 * matches what the user sees. Returns 0 when the view fits without one. */
static int scrollbar_geom(App *a, double *rx, double *ry, double *rw,
                          double *rh, double *ty, double *th, double *pos)
{
    double top = file_top_y(a);
    double bottom = a->WIN_H - STATUS_H;
    double track_h = bottom - top - 12.0;
    if (track_h < 40.0) return 0;

    int icon_view = a->view == VIEW_ICONS || a->view == VIEW_TILES;
    int max, visible, total;
    if (icon_view) {
        IconGrid g;
        icon_grid(a, &g);
        max = icon_scroll_max(a, &g);
        visible = g.rows;
        total = (a->n_ents + g.cols - 1) / g.cols;
    } else {
        max = list_scroll_max(a);
        visible = (int)((bottom - top) / list_row_h(a));
        if (visible < 1) visible = 1;
        total = a->n_ents;
    }
    if (max <= 0 || visible <= 0 || total <= visible) return 0;

    double v = (double)a->scroll;
    if (v < 0.0) v = 0.0;
    if (v > (double)max) v = (double)max;
    v /= (double)max;

    double w = SCROLLBAR_W;
    double x = file_scrollbar_x(a);
    double y = top + 6.0;
    double thumb_h = track_h * (double)visible / (double)total;
    if (thumb_h < 28.0) thumb_h = 28.0;
    if (thumb_h > track_h) thumb_h = track_h;
    double thumb_y = y + v * (track_h - thumb_h);

    if (rx) *rx = x;
    if (ry) *ry = y;
    if (rw) *rw = w;
    if (rh) *rh = track_h;
    if (ty) *ty = thumb_y;
    if (th) *th = thumb_h;
    if (pos) *pos = v;
    return 1;
}

/* Move the scroll target to a fraction of the scrollbar track. */
static void scrollbar_set(App *a, double frac)
{
    double x, y, w, h, ty, th, cur;
    if (!scrollbar_geom(a, &x, &y, &w, &h, &ty, &th, &cur)) return;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;

    int max;
    if (a->view == VIEW_ICONS || a->view == VIEW_TILES) {
        IconGrid g;
        icon_grid(a, &g);
        max = icon_scroll_max(a, &g);
        int idx = (int)lround(frac * (double)max);
        if (idx > max) idx = max;
        if (idx < 0) idx = 0;
        a->scroll = (idx / g.cols) * g.cols;
    } else {
        max = list_scroll_max(a);
        a->scroll = (int)lround(frac * (double)max);
    }
    a->dirty = 1;
}

/* Hit tests follow what is drawn. */
static int scroll_hit(App *a)
{
    return a->scroll;
}

static int icon_grid_hit(App *a, double x, double y, int *idx)
{
    IconGrid g;
    icon_grid(a, &g);
    if (x < g.x0 || y < g.y0 || y >= a->WIN_H - STATUS_H) return 0;
    int col = (int)((x - g.x0) / g.tw);
    if (col < 0 || col >= g.cols) return 0;

    /* Match the row offset used by paint, so the card under the pointer is
     * the one actually drawn. */
    double sv = (double)a->scroll;
    int max = icon_scroll_max(a, &g);
    if (sv < 0.0) sv = 0.0;
    if (sv > (double)max) sv = (double)max;
    double srow = sv / (double)g.cols;
    int row = (int)floor((y - g.y0) / g.th + srow + 1e-9);
    if (row < 0) return 0;
    int i = row * g.cols + col;
    if (i < 0 || i >= a->n_ents) return 0;

    double rx, ry, rw, rh;
    icon_sel_rect(&g, g.x0 + col * g.tw, g.y0 + (row - srow) * g.th,
                  &rx, &ry, &rw, &rh);
    if (x < rx || x >= rx + rw || y < ry || y >= ry + rh) return 0;
    if (idx) *idx = i;
    return 1;
}

/* Wrapped two-line labels are re-shaped for every visible cell on every
 * repaint. The result depends only on (name, size, weight, max_w), so memoize
 * it: same text in, same two lines out. */
#define LABEL_CACHE 128
static struct {
    char name[NAME_MAX + 1];
    double size;
    double max_w;
    int weight;
    char out[2][NAME_MAX + 1];
} g_label_cache[LABEL_CACHE];
static int g_label_cache_next;

static void label_cache_clear(void)
{
    memset(g_label_cache, 0, sizeof g_label_cache);
    g_label_cache_next = 0;
}

static void icon_label_lines_body(cairo_t *cr, const char *name, double size,
                                  int weight, double max_w,
                                  char out[2][NAME_MAX + 1])
{
    out[0][0] = out[1][0] = '\0';
    if (!name || !*name) return;
    char text[NAME_MAX + 1];
    snprintf(text, sizeof text, "%s", name);

    PangoLayout *l = layout_make(cr, text, size, weight, 0.0);
    pango_layout_set_width(l, (int)lround(max_w * PANGO_SCALE));
    pango_layout_set_wrap(l, PANGO_WRAP_WORD_CHAR);
    int n = pango_layout_get_line_count(l);
    if (n > 2) {
        PangoLayoutLine *ln = pango_layout_get_line(l, 1);
        int end = ln->start_index + ln->length;
        size_t total = strlen(text);
        if (end > (int)total) end = (int)total;
        char clipped[NAME_MAX + 1];
        snprintf(clipped, sizeof clipped, "%.*s", end, text);
        ui_ellipsize(cr, clipped, sizeof clipped, size, weight, max_w);
        g_object_unref(l);
        icon_label_lines_body(cr, clipped, size, weight, max_w, out);
        return;
    }
    for (int i = 0; i < n && i < 2; i++) {
        PangoLayoutLine *ln = pango_layout_get_line(l, i);
        snprintf(out[i], NAME_MAX + 1, "%.*s", ln->length,
                 text + ln->start_index);
    }
    g_object_unref(l);
}

static void icon_label_lines(cairo_t *cr, const char *name, double size,
                             int weight, double max_w,
                             char out[2][NAME_MAX + 1])
{
    if (name && *name) {
        for (int i = 0; i < LABEL_CACHE; i++) {
            if (g_label_cache[i].name[0] && g_label_cache[i].size == size &&
                g_label_cache[i].weight == weight &&
                g_label_cache[i].max_w == max_w &&
                !strcmp(g_label_cache[i].name, name)) {
                memcpy(out, g_label_cache[i].out,
                       sizeof g_label_cache[i].out);
                return;
            }
        }
    }
    icon_label_lines_body(cr, name, size, weight, max_w, out);
    if (name && *name) {
        int slot = g_label_cache_next;
        g_label_cache_next = (g_label_cache_next + 1) % LABEL_CACHE;
        snprintf(g_label_cache[slot].name, sizeof g_label_cache[slot].name,
                 "%s", name);
        g_label_cache[slot].size = size;
        g_label_cache[slot].weight = weight;
        g_label_cache[slot].max_w = max_w;
        memcpy(g_label_cache[slot].out, out,
               sizeof g_label_cache[slot].out);
    }
}

static void select_in_rect(App *a, double x0, double y0, double x1, double y1,
                           int additive)
{
    post_xfer_disarm(a);
    if (!a->selected) return;
    double lx = x0 < x1 ? x0 : x1, rx = x0 > x1 ? x0 : x1;
    double ty = y0 < y1 ? y0 : y1, by = y0 > y1 ? y0 : y1;
    if (!additive) select_none(a);
    /* Compute the grid once and only walk visible cells. Rebuilding the grid
     * per entry made rubber-band selection an O(n_ents) hotspot on every
     * pointer-motion event. */
    IconGrid g;
    icon_grid(a, &g);
    int last = a->scroll + g.rows * g.cols;
    if (last > a->n_ents) last = a->n_ents;
    for (int i = a->scroll; i < last; i++) {
        int rel = i - a->scroll;
        int row = rel / g.cols, col = rel % g.cols;
        double cx, cy, cw, ch;
        icon_sel_rect(&g, g.x0 + col * g.tw, g.y0 + row * g.th,
                      &cx, &cy, &cw, &ch);
        if (cx > rx || cx + cw < lx || cy > by || cy + ch < ty)
            continue;
        if (!a->selected[i]) {
            a->selected[i] = 1;
            a->n_selected++;
        }
        a->sel = i;
    }
}

/* Same path start as jtwpi's jti_rounded_rect(): just past the top-left
 * radius, clockwise.  That keeps the bottom-center dash offset identical. */
static void lap_rounded_rect(cairo_t *cr, double x, double y,
                             double w, double h, double r)
{
    rounded_rect_path(cr, x, y, w, h, r, 1);
}

/* Menu popups use the same timing for a lap around their own border. */
static double menu_popup_elapsed_ms(const Menu *m)
{
    return m ? lap_elapsed_ms(m->popup_anim_start) : SEL_LAP_MS;
}

static int menu_popup_anim_active(const Menu *m)
{
    return m && m->app && m->app->border_anim_enabled &&
           m->popup_anim_active && menu_popup_elapsed_ms(m) < SEL_LAP_MS;
}

typedef int (*MenuWalkFn)(Menu *m, void *ctx);

static int menu_tree_walk(Menu *m, MenuWalkFn fn, void *ctx)
{
    if (!m) return 0;
    if (fn(m, ctx)) return 1;
    for (int i = 0; i < m->n; i++)
        if (menu_tree_walk(m->items[i].sub, fn, ctx)) return 1;
    return 0;
}

static int menu_tick_node(Menu *m, void *ctx)
{
    double now = *(double *)ctx;
    if (m->popup_anim_active && m->popup_anim_start > 0.0) {
        if ((now - m->popup_anim_start) * 1000.0 >= SEL_LAP_MS) {
            m->popup_anim_active = 0;
            m->popup_anim_start = 0.0;
        }
        /* Keep repainting while the segment moves, and once more for the
         * clean static border after it finishes. */
        m->dirty = 1;
    }
    return 0;
}

static void menu_tree_tick(Menu *m, double now)
{
    menu_tree_walk(m, menu_tick_node, &now);
}

static int menu_anim_node(Menu *m, void *ctx)
{
    (void)ctx;
    return menu_popup_anim_active(m);
}

static int menu_tree_anim_active(const Menu *m)
{
    return menu_tree_walk((Menu *)m, menu_anim_node, NULL);
}

/* One accent segment runs clockwise from bottom center all the way around
 * the selection border, with the same fade, width, halo and timing as jtwpi. */
static void draw_sel_lap(cairo_t *cr, double x, double y,
                         double w, double h, double r, double progress)
{
    double top = w - 2.0 * r, side = h - 2.0 * r;
    double perimeter = 2.0 * (top + side) + 2.0 * PI * r;
    if (perimeter <= 2.0) return;

    double start = 1.5 * top + side + PI * r;
    double travelled = progress * perimeter;
    double seg = fmin(SEL_LAP_MAX_SEG,
                      fmax(SEL_LAP_MIN_SEG, perimeter / 10.0));
    seg = fmin(seg, perimeter / 2.0);

    double alpha = 1.0;
    if (progress < 0.08) alpha = progress / 0.08;
    else if (progress > 0.92) alpha = (1.0 - progress) / 0.08;
    if (alpha <= 0.0) return;

    cairo_save(cr);
    double dash[2] = { seg, perimeter - seg };
    cairo_set_dash(cr, dash, 2, -fmod(start + travelled, perimeter));
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);

    /* cairo_stroke() clears the path, so rebuild it for the crisp core. */
    lap_rounded_rect(cr, x, y, w, h, r);
    rgba(cr, C_ACCENT_HI, alpha * 0.18);
    cairo_set_line_width(cr, SEL_LAP_WIDTH + 5.0);
    cairo_stroke(cr);

    lap_rounded_rect(cr, x, y, w, h, r);
    rgba(cr, C_ACCENT_HI, alpha);
    cairo_set_line_width(cr, SEL_LAP_WIDTH);
    cairo_stroke(cr);
    cairo_restore(cr);
}

static void draw_files(App *a, cairo_t *cr)
{
    double x0 = SIDEBAR_W;
    double vw = a->WIN_W - SIDEBAR_W;
    /* Search results always use list rows so the containing directory fits
     * underneath the name. The normal view is restored when search closes. */
    int icon_view = !a->search_active &&
                    (a->view == VIEW_ICONS || a->view == VIEW_TILES);
    double list_y = file_top_y(a);
    double list_h = a->WIN_H - list_y - STATUS_H;

    /* Windows Explorer only shows column headers in Details view. Like the
     * toolbar, the header has no opaque fill so the window gradient shows
     * through; the hairline below is enough to separate it from the list. */
    if (!icon_view) {
        rgba(cr, C_FG, 0.06);
        cairo_set_line_width(cr, 1.0);
        cairo_move_to(cr, x0, TOOLBAR_H + COLHEAD_H - 0.5);
        cairo_line_to(cr, a->WIN_W, TOOLBAR_H + COLHEAD_H - 0.5);
        cairo_stroke(cr);

        text_draw(cr, a->search_active ? "Name / Location" : "Name",
                  11, 600, C_DIM, 0.95, x0 + 46.0,
                  TOOLBAR_H + 7.0, ALIGN_LEFT, 0.5);
        if (a->view == VIEW_DETAILS && !a->search_active) {
            text_draw(cr, "Date modified", 11, 600, C_DIM, 0.95,
                      x0 + 350.0, TOOLBAR_H + 7.0, ALIGN_LEFT, 0.5);
            text_draw(cr, "Type", 11, 600, C_DIM, 0.95,
                      x0 + 570.0, TOOLBAR_H + 7.0, ALIGN_LEFT, 0.5);
            text_draw(cr, "Size", 11, 600, C_DIM, 0.95,
                      file_scrollbar_x(a) - SEARCH_SCROLL_GUTTER - 2.0,
                      TOOLBAR_H + 7.0, ALIGN_RIGHT, 0.5);
        }
    }

    cairo_save(cr);
    cairo_rectangle(cr, x0, list_y, vw, list_h);
    cairo_clip(cr);

    double lap_progress = post_sel_anim_active(a) ?
                          post_sel_elapsed_ms(a) / SEL_LAP_MS : 0.0;

    if (icon_view) {
        IconGrid g;
        icon_grid(a, &g);
        a->scroll_max = icon_scroll_max(a, &g);

        int first = a->scroll;
        if (first < 0) first = 0;
        first = (first / g.cols) * g.cols;
        if (first > a->scroll_max) first = a->scroll_max;
        a->scroll = first;

        /* Draw from the scroll position. */
        double sv = (double)a->scroll;
        if (sv < 0.0) sv = 0.0;
        if (sv > (double)a->scroll_max) sv = (double)a->scroll_max;
        double srow = sv / (double)g.cols;
        int first_row = (int)floor(srow + 1e-9);
        int count = (g.rows + 2) * g.cols;

        double icon_sz = a->view == VIEW_TILES ? 64.0 : 48.0;
        for (int k = 0; k < count; k++) {
            int i = first_row * g.cols + k;
            if (i < 0 || i >= a->n_ents) continue;
            Entry *e = &a->ents[i];
            int rel = k;
            int col = rel % g.cols, row = rel / g.cols;
            double cell_x = g.x0 + col * g.tw;
            double cell_y = g.y0 + (first_row + row - srow) * g.th;
            if (cell_y > a->WIN_H - STATUS_H || cell_y + g.th < list_y) continue;
            double cx = cell_x + g.tw / 2.0;

            double sx, sy, sw, sh;
            icon_sel_rect(&g, cell_x, cell_y, &sx, &sy, &sw, &sh);
            if (a->selected[i] || i == a->sel || i == a->hover_row) {
                rgba(cr, C_ACCENT,
                     a->selected[i] ? 0.20 : (i == a->sel ? 0.10 : 0.05));
                rounded_rect(cr, sx, sy, sw, sh, 8.0);
                cairo_fill(cr);
                /* Keep the fill, but let the travelling segment stand in for
                 * the static border until the lap finishes. */
                if (a->selected[i] && !post_sel_entry_pending(a, i)) {
                    rgba(cr, C_ACCENT_HI, 0.95);
                    cairo_set_line_width(cr, 1.2);
                    rounded_rect(cr, sx, sy, sw, sh, 8.0);
                    cairo_stroke(cr);
                }
            }

            double icon_top = a->view == VIEW_TILES ? 6.0 : 8.0;
            icon_draw_entry(a, cr, e, icon_sz,
                            cx - icon_sz / 2.0, cell_y + icon_top, 1);

            char lines[2][NAME_MAX + 1];
            /* Same font and color as the list-layout item names. */
            icon_label_lines(cr, e->name, 12, 400, g.tw - 32.0, lines);
            double label_gap = a->view == VIEW_TILES ? 6.0 : 8.0;
            double label_y = cell_y + icon_top + icon_sz + label_gap;
            text_draw(cr, lines[0], 12, 400, C_FG, 1.0,
                      cx, label_y, ALIGN_CENTER, 0.0);
            if (lines[1][0])
                text_draw(cr, lines[1], 12, 400, C_FG, 1.0,
                          cx, label_y + 14.0, ALIGN_CENTER, 0.0);
            if (a->selected[i] && post_sel_entry_pending(a, i))
                draw_sel_lap(cr, sx, sy, sw, sh, 8.0, lap_progress);
        }

        if (a->drag_select) {
            double mx = a->drag_x0 < a->drag_x1 ? a->drag_x0 : a->drag_x1;
            double my = a->drag_y0 < a->drag_y1 ? a->drag_y0 : a->drag_y1;
            double mw = fabs(a->drag_x1 - a->drag_x0);
            double mh = fabs(a->drag_y1 - a->drag_y0);
            rgba(cr, C_ACCENT, 0.12);
            rounded_rect(cr, mx, my, mw, mh, 3.0);
            cairo_fill(cr);
            rgba(cr, C_ACCENT, 0.75);
            cairo_set_line_width(cr, 1.0);
            rounded_rect(cr, mx + 0.5, my + 0.5,
                         mw - 1.0, mh - 1.0, 2.5);
            cairo_stroke(cr);
        }
    } else {
        double rh = list_row_h(a);
        int visible = (int)(list_h / rh) + 1;
        a->scroll_max = list_scroll_max(a);
        int first = a->scroll;
        if (first < 0) first = 0;
        if (first > a->scroll_max) first = a->scroll_max;
        a->scroll = first;

        double sv = (double)a->scroll;
        if (sv < 0.0) sv = 0.0;
        if (sv > (double)a->scroll_max) sv = (double)a->scroll_max;
        int base = (int)floor(sv);
        double frac = sv - (double)base;
        for (int k = -1; k <= visible; k++) {
            int i = base + k;
            if (i < 0 || i >= a->n_ents) continue;
            Entry *e = &a->ents[i];
            double y = list_y + (k - frac) * rh;

            double sel_x = 0.0, sel_y = 0.0, sel_w = 0.0, sel_h = 0.0;
            double sel_r = 6.0;
            if (a->search_active) {
                /* Result rows are rounded cards with room for two lines, so
                 * hover/selection targets are much larger than a normal row. */
                double hx, hy, hw, hh;
                search_row_card(a, x0, y, &hx, &hy, &hw, &hh);
                sel_x = hx; sel_y = hy; sel_w = hw; sel_h = hh;
                if (a->selected[i])
                    selected_box(cr, hx, hy, hw, hh);
                else if (i == a->hover_row) {
                    rounded_rect(cr, hx, hy, hw, hh, 6.0);
                    rgba(cr, C_FG, 0.065);
                    cairo_fill(cr);
                }
                if (i > 0) {
                    rgba(cr, C_FG, 0.035);
                    cairo_set_line_width(cr, 1.0);
                    cairo_move_to(cr, hx, y + rh - 0.5);
                    cairo_line_to(cr, hx + hw, y + rh - 0.5);
                    cairo_stroke(cr);
                }
                rounded_rect(cr, x0 + 16.0, y + 12.0, 32.0, 32.0, 8.0);
                rgba(cr, C_FG, 0.045);
                cairo_fill(cr);
                icon_draw_entry(a, cr, e, 24.0, x0 + 20.0, y + 16.0, 0);

                char label[NAME_MAX + 1], dir[PATH_MAX];
                snprintf(label, sizeof label, "%s", e->name);
                double label_w = vw - 92.0;
                ui_ellipsize(cr, label, sizeof label, 13, 600, label_w);
                /* Two text lines are vertically centered in the 56px card,
                 * so the location line keeps real breathing room at the
                 * bottom instead of sitting on the border. */
                text_draw(cr, label, 13, 600,
                          a->selected[i] ? C_ACCENT : C_FG, 1.0,
                          x0 + 60.0, y + 12.0, ALIGN_LEFT, 0.0);
                search_rel_dir(a, e, dir, sizeof dir);
                ui_ellipsize(cr, dir, sizeof dir, 10.5, 400, label_w);
                text_draw(cr, dir, 10.5, 400, C_FAINT, 0.85,
                          x0 + 60.0, y + 30.0, ALIGN_LEFT, 0.0);
            } else {
                list_row_card(a, x0, y,
                              &sel_x, &sel_y, &sel_w, &sel_h, &sel_r);
                if (a->selected[i])
                    selected_box(cr, sel_x, sel_y, sel_w, sel_h);
                else if (i == a->hover_row) {
                    rounded_rect(cr, sel_x, sel_y, sel_w, sel_h, sel_r);
                    rgba(cr, C_FG, 0.045);
                    cairo_fill(cr);
                }
                icon_draw_entry(a, cr, e, 19.0, x0 + 16.0, y + 4.0, 0);
                char label[NAME_MAX + 1];
                snprintf(label, sizeof label, "%s", e->name);
                ui_ellipsize(cr, label, sizeof label, 12, 400, 280.0);
                /* 19px icons end ~21px below the row origin; align text ink
                 * bottoms with that instead of sitting them near the top. */
                text_draw(cr, label, 12, 400,
                          a->selected[i] ? C_ACCENT : C_FG, 1.0,
                          x0 + 46.0, y + 7.0, ALIGN_LEFT, 0.0);
                if (a->view == VIEW_DETAILS) {
                    char date[64];
                    fmt_date(date, sizeof date, e->mtime);
                    text_draw(cr, date, 11, 400, C_DIM, 0.85,
                              x0 + 350.0, y + 8.0, ALIGN_LEFT, 0.0);
                    char type[48];
                    snprintf(type, sizeof type, "%s", e->type);
                    ui_ellipsize(cr, type, sizeof type, 11, 400, 170.0);
                    text_draw(cr, type, 11, 400, C_DIM, 0.85,
                              x0 + 570.0, y + 8.0, ALIGN_LEFT, 0.0);
                    char sz[32];
                    entry_size_text(a, e, sz, sizeof sz);
                    text_draw(cr, sz, 11, 400, C_DIM, 0.85,
                              file_scrollbar_x(a) - SEARCH_SCROLL_GUTTER - 2.0,
                              y + 8.0, ALIGN_RIGHT, 0.0);
                }
            }
            if (a->selected[i] && post_sel_entry_pending(a, i))
                draw_sel_lap(cr, sel_x, sel_y, sel_w, sel_h, sel_r,
                             lap_progress);
        }
    }

    if (a->n_ents == 0) {
        /* Center the placeholder in the file area, not the whole window, and
         * derive its box and type sizes from the available content rect so it
         * stays proportionate when the window is resized. */
        double rw = DESIGN_W - SIDEBAR_W;
        double rh = DESIGN_H - TOOLBAR_H - COLHEAD_H - STATUS_H;
        double s = fmin(vw / rw, list_h / rh);
        if (s < 0.62) s = 0.62;
        if (s > 1.65) s = 1.65;

        double bw = fmin(vw * 0.56, 460.0 * s);
        double bh = fmin(list_h * 0.56, 250.0 * s);
        if (bw < 220.0) bw = fmin(220.0, vw - 24.0);
        if (bh < 150.0) bh = fmin(150.0, list_h - 24.0);
        if (bw < 160.0) bw = vw - 16.0;
        if (bh < 110.0) bh = list_h - 16.0;
        if (bw < 40.0) bw = vw;
        if (bh < 40.0) bh = list_h;

        double bx = x0 + (vw - bw) / 2.0;
        double by = list_y + (list_h - bh) / 2.0;
        double cx = bx + bw / 2.0;
        double cy = by + bh / 2.0;

        double rad = fmin(16.0 * s, bh / 2.0);
        rounded_rect(cr, bx, by, bw, bh, rad);
        rgba(cr, C_FG, 0.035);
        cairo_fill(cr);
        rgba(cr, C_BORDER, 0.28);
        cairo_set_line_width(cr, 1.0);
        rounded_rect(cr, bx + 0.5, by + 0.5, bw - 1.0, bh - 1.0,
                     rad > 0.5 ? rad - 0.5 : 0.0);
        cairo_stroke(cr);

        if (a->search_active) {
            double is = fmax(56.0 * s, 40.0);
            double ts = fmax(13.0 * s, 11.0);
            double ss = fmax(10.0 * s, 9.0);
            double g1 = 16.0 * s, g2 = 8.0 * s;
            double group_h = is + g1 + ts * 1.25 + g2 + ss * 1.25 + 12.0 * s;
            double top = cy - group_h / 2.0;

            icon_draw(a, cr, "system-search-symbolic", is,
                      cx - is / 2.0, top);
            text_draw(cr, "No matches", ts, 400, C_DIM, 0.85,
                      cx, top + is + g1, ALIGN_CENTER, 0.2 * s);
            char where[PATH_MAX], label[PATH_MAX + 8];
            snprintf(where, sizeof where, "%s", a->cwd);
            ui_ellipsize(cr, where, sizeof where, ss, 400, bw - 40.0 * s);
            snprintf(label, sizeof label, "in %s", where);
            text_draw(cr, label, ss, 400, C_FAINT, 0.7,
                      cx, top + is + g1 + ts * 1.25 + g2,
                      ALIGN_CENTER, 0.2 * s);
        } else {
            double is = fmax(64.0 * s, 40.0);
            double ts = fmax(13.0 * s, 11.0);
            double g1 = 16.0 * s;
            double group_h = is + g1 + ts * 1.25 + 12.0 * s;
            double top = cy - group_h / 2.0;

            icon_draw(a, cr, "folder", is, cx - is / 2.0, top);
            text_draw(cr, "This folder is empty", ts, 400, C_DIM, 0.8,
                      cx, top + is + g1, ALIGN_CENTER, 0.2 * s);
        }
    }
    cairo_restore(cr);
}

/* Accent-colored scrollbar in the file view's right gutter. */
static void draw_scrollbar(App *a, cairo_t *cr)
{
    double x, y, w, h, ty, th, frac;
    if (!scrollbar_geom(a, &x, &y, &w, &h, &ty, &th, &frac)) return;

    rgba(cr, C_FG, 0.045);
    rounded_rect(cr, x, y, w, h, w / 2.0);
    cairo_fill(cr);
    rgba(cr, C_BORDER, 0.30);
    cairo_set_line_width(cr, 1.0);
    rounded_rect(cr, x + 0.5, y + 0.5, w - 1.0, h - 1.0, (w - 1.0) / 2.0);
    cairo_stroke(cr);

    /* C_ACCENT is updated live by jtfilesctl, so the thumb follows the scheme. */
    double alpha = a->sb_drag ? 1.0 : (a->sb_hover ? 0.95 : 0.82);
    rgba(cr, C_ACCENT, alpha);
    rounded_rect(cr, x + 1.0, ty, w - 2.0, th, (w - 2.0) / 2.0);
    cairo_fill(cr);
    rgba(cr, C_ACCENT_HI, 0.45 * alpha);
    rounded_rect(cr, x + 2.0, ty + 1.0, w - 4.0, th - 2.0, (w - 4.0) / 2.0);
    cairo_fill(cr);
}

static void draw_status(App *a, cairo_t *cr)
{
    double y = a->WIN_H - STATUS_H;
    cairo_rectangle(cr, 0, y, a->WIN_W, STATUS_H);
    rgba(cr, 0x0A0A0B, 1.0);
    cairo_fill(cr);
    rgba(cr, C_FG, 0.07);
    cairo_set_line_width(cr, 1.0);
    cairo_move_to(cr, 0, y + 0.5);
    cairo_line_to(cr, a->WIN_W, y + 0.5);
    cairo_stroke(cr);

    char msg[400];
    if (a->status[0] && mono_sec() - a->status_t < 8.0)
        snprintf(msg, sizeof msg, "%s", a->status);
    else if (a->search_active && a->search_pending)
        snprintf(msg, sizeof msg, "Searching for “%s”…", a->search);
    else if (a->search_active)
        snprintf(msg, sizeof msg, "%d result%s%s%s",
                 a->n_ents, a->n_ents == 1 ? "" : "s",
                 a->search_truncated ? "+" : "",
                 a->n_selected ? "  •  selected" : "");
    else snprintf(msg, sizeof msg, "%d item%s%s", a->n_ents,
                  a->n_ents == 1 ? "" : "s",
                  a->n_selected ? "  •  selected" : "");
    text_draw(cr, msg, 11, 400, C_DIM, 0.9, 18.0, y + 8.0,
              ALIGN_LEFT, 0.1);
    text_draw(cr, "JT FILES", 10, 600, C_FAINT, 0.75,
              a->WIN_W - 18.0, y + 8.0, ALIGN_RIGHT, 1.2);
}

static void draw_dialog_content(App *a, cairo_t *cr, double x, double y)
{
    Dialog *d = &a->dialog;
    double w = 460.0, h = (double)dialog_height(d->type);

    cairo_set_source_rgba(cr, 0, 0, 0, 0.5);
    cairo_rectangle(cr, x + 3.0, y + 5.0, w, h);
    cairo_fill(cr);
    cairo_pattern_t *g = cairo_pattern_create_linear(x, y, x, y + h);
    cairo_pattern_add_color_stop_rgba(g, 0, R_(0x161719), G_(0x161719),
                                      B_(0x161719), 1);
    cairo_pattern_add_color_stop_rgba(g, 1, R_(0x0E0E10), G_(0x0E0E10),
                                      B_(0x0E0E10), 1);
    cairo_set_source(cr, g);
    cairo_rectangle(cr, x, y, w, h);
    cairo_fill(cr);
    cairo_pattern_destroy(g);

    text_draw(cr, d->title, 14, 600, C_FG, 0.96, x + 20.0, y + 18.0,
              ALIGN_LEFT, 0.0);
    rgba(cr, C_FG, 0.06);
    cairo_move_to(cr, x + 20.0, y + 46.5);
    cairo_line_to(cr, x + w - 20.0, y + 46.5);
    cairo_stroke(cr);

    if (d->type == 3) {
        for (int i = 0; i < d->nlines; i++)
            text_draw(cr, d->lines[i], 12, 400, i == 0 ? C_FG : C_DIM,
                      0.92, x + 22.0, y + 66.0 + i * 26.0,
                      ALIGN_LEFT, 0.0);
    } else if (d->type == 5) {
        text_draw(cr, "File type:", 11, 400, C_DIM, 0.9,
                  x + 22.0, y + 68.0, ALIGN_LEFT, 0.0);
        text_draw(cr, d->text, 12, 500, C_FG, 0.96,
                  x + 96.0, y + 68.0, ALIGN_LEFT, 0.0);

        double lx = x + 22.0, ly = y + 84.0;
        double lw = w - 44.0, lh = APP_CHOICE_ROWS * 26.0 + 14.0;
        rounded_rect(cr, lx, ly, lw, lh, 7.0);
        rgba(cr, 0x070708, 1.0);
        cairo_fill(cr);
        rgba(cr, C_ACCENT, 0.55);
        cairo_set_line_width(cr, 1.0);
        rounded_rect(cr, lx + 0.5, ly + 0.5, lw - 1.0, lh - 1.0, 6.5);
        cairo_stroke(cr);
        if (d->nchoices == 0) {
            text_draw(cr, "No compatible applications found", 12, 400,
                      C_DIM, 0.9, lx + 12.0, ly + 22.0,
                      ALIGN_LEFT, 0.0);
        }
        for (int r = 0; r < APP_CHOICE_ROWS; r++) {
            int i = d->first + r;
            if (i >= d->nchoices) break;
            int app = d->choices[i];
            if (app < 0 || app >= a->n_apps) continue;
            double ry = ly + 7.0 + r * 26.0;
            if (i == d->selected) {
                rounded_rect(cr, lx + 5.0, ry, lw - 10.0, 24.0, 5.0);
                rgba(cr, C_ACCENT, 0.24);
                cairo_fill(cr);
            }
            char label[256];
            snprintf(label, sizeof label, "%s", a->apps[app].name);
            ui_ellipsize(cr, label, sizeof label, 12, 500, lw - 30.0);
            text_draw(cr, label, 12, i == d->selected ? 600 : 400,
                      i == d->selected ? C_FG : C_DIM, 0.94,
                      lx + 12.0, ry + 6.0, ALIGN_LEFT, 0.0);
        }
    } else if (d->type == 4) {
        char msg[512];
        snprintf(msg, sizeof msg, "%s", d->text);
        ui_ellipsize(cr, msg, sizeof msg, 12, 400, w - 44.0);
        text_draw(cr, msg, 12, 400, C_DIM, 0.92,
                  x + 22.0, y + 76.0, ALIGN_LEFT, 0.0);
    } else {
        const char *label = d->type == 2 ? "Name:" :
                            d->type == 6 ? "Archive name:" : "New name:";
        text_draw(cr, label, 11, 400,
                  C_DIM, 0.9, x + 22.0, y + 68.0, ALIGN_LEFT, 0.0);
        rounded_rect(cr, x + 22.0, y + 84.0, w - 44.0, 34.0, 7.0);
        rgba(cr, 0x070708, 1.0);
        cairo_fill(cr);
        rgba(cr, C_ACCENT, 0.75);
        cairo_set_line_width(cr, 1.0);
        rounded_rect(cr, x + 22.5, y + 84.5, w - 45.0, 33.0, 6.5);
        cairo_stroke(cr);
        char txt[512];
        snprintf(txt, sizeof txt, "%s", d->text);
        ui_ellipsize(cr, txt, sizeof txt, 12, 400, w - 90.0);
        text_draw(cr, txt, 12, 400, C_FG, 0.96,
                  x + 32.0, y + 94.0, ALIGN_LEFT, 0.0);
        if (a->caret_on)
            caret_draw(cr, d->text, d->cursor, 12, 400,
                       x + 32.0, y + 95.0, y + 107.5, w - 90.0);
    }

    const char *ok = d->type == 3 ? "Close" :
                     (d->type == 4 ? "Delete" : "OK");
    double bw = 84.0, by = y + h - 48.0;
    rounded_rect(cr, x + w - 22.0 - bw * 2.0 - 8.0, by, bw, 32.0, 7.0);
    rgba(cr, C_FG, 0.06);
    cairo_fill(cr);
    text_draw(cr, "Cancel", 12, 500, C_DIM, 0.95,
              x + w - 22.0 - bw * 2.0 - 8.0 + bw / 2.0, by + 8.0,
              ALIGN_CENTER, 0.0);
    rounded_rect(cr, x + w - 22.0 - bw, by, bw, 32.0, 7.0);
    rgba(cr, d->type == 4 ? C_DANGER : C_ACCENT, 1.0);
    cairo_fill(cr);
    /* The rename dialog keeps its OK label white on the accent fill; other
     * accent buttons stay dark-on-accent. */
    text_draw(cr, ok, 12, 600,
              d->type == 4 || d->type == 1 ? C_FG : C_ON_ACCENT, 1.0,
              x + w - 22.0 - bw / 2.0, by + 8.0, ALIGN_CENTER, 0.0);
}

/* Prepare a Cairo context on a shared-memory window buffer.  */

static cairo_t *shm_surface_begin(ShmBuf *b, int w, int h, double scale,
                                  int transparent, unsigned fill,
                                  cairo_surface_t **surf_out)
{
    cairo_surface_t *surf = cairo_image_surface_create_for_data(
        b->data, CAIRO_FORMAT_ARGB32, w, h, w * 4);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return NULL;
    }
    cairo_t *cr = cairo_create(surf);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    if (transparent) cairo_set_source_rgba(cr, 0, 0, 0, 0);
    else rgba(cr, fill, 1.0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_scale(cr, scale, scale);
    *surf_out = surf;
    return cr;
}

static void menu_paint(App *a, Menu *m, ShmBuf *b)
{
    cairo_surface_t *surf;
    cairo_t *cr = shm_surface_begin(b, b->width, b->height, a->scale,
                                    1, 0, &surf);
    if (!cr) return;

    double popup_ms = menu_popup_elapsed_ms(m);
    int popup_lap = menu_popup_anim_active(m);
    double popup_progress = popup_lap ? popup_ms / SEL_LAP_MS : 1.0;

    /* Clip the offset shadow to the panel path: otherwise it fills the
     * transparent wedges outside the bottom rounded corners, which show up
     * as black artifacts under the popup. */
    cairo_save(cr);
    rounded_rect(cr, 0.0, 0.0, m->w, m->h, 8.0);
    cairo_clip(cr);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.45);
    rounded_rect(cr, 2.0, 4.0, m->w, m->h, 8.0);
    cairo_fill(cr);
    cairo_restore(cr);
    cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, m->h);
    cairo_pattern_add_color_stop_rgba(g, 0, R_(0x1A1B1D), G_(0x1A1B1D),
                                      B_(0x1A1B1D), 0.98);
    cairo_pattern_add_color_stop_rgba(g, 1, R_(0x111113), G_(0x111113),
                                      B_(0x111113), 0.98);
    cairo_set_source(cr, g);
    rounded_rect(cr, 0, 0, m->w, m->h, 8.0);
    cairo_fill(cr);
    cairo_pattern_destroy(g);
    rgba(cr, C_BORDER, 0.85);
    cairo_set_line_width(cr, 1.0);
    rounded_rect(cr, 0.5, 0.5, m->w - 1.0, m->h - 1.0, 7.5);
    cairo_stroke(cr);
    if (popup_lap) {
        /* Inset enough for the 3px lap stroke to stay inside the buffer. */
        draw_sel_lap(cr, 2.5, 2.5, m->w - 5.0, m->h - 5.0, 6.0,
                     popup_progress);
    }

    /* Only the rows scroll; the popup frame and later scrollbar stay put. */
    const double lpad = 14.0;
    const double rpad = 14.0;
    const double gutter = m->max_scroll > 0 ? 14.0 : 0.0;
    cairo_save(cr);
    cairo_rectangle(cr, 1.0, 1.0, m->w - 2.0 - gutter, m->h - 2.0);
    cairo_clip(cr);
    cairo_translate(cr, 0.0, -(double)m->scroll);

    int cy = 5;
    double right = m->w - gutter;
    for (int i = 0; i < m->n; i++) {
        MenuItem *it = &m->items[i];
        int hh = it->kind == 1 ? 9 : 26;
        if (it->kind == 1) {
            rgba(cr, C_FG, 0.09);
            cairo_set_line_width(cr, 1.0);
            cairo_move_to(cr, 10.0, cy + 4.0);
            cairo_line_to(cr, right - 10.0, cy + 4.0);
            cairo_stroke(cr);
        } else {
            int hot = i == m->hover && it->enabled;
            if (hot) {
                rgba(cr, C_ACCENT, 0.28);
                rounded_rect(cr, 5.0, cy, right - 10.0, hh, 4.0);
                cairo_fill(cr);
            }
            unsigned col = it->enabled ? (hot ? C_FG : 0xE8E8E8) : C_FAINT;
            if (it->kind == 3 && it->checked) {
                rgba(cr, C_ACCENT, 0.95);
                cairo_move_to(cr, 12.0, cy + 12.0);
                cairo_line_to(cr, 15.5, cy + 16.0);
                cairo_line_to(cr, 22.0, cy + 7.0);
                cairo_set_line_width(cr, 2.0);
                cairo_stroke(cr);
            }
            double lx = it->kind == 3 ? 29.0 : lpad;
            if (it->icon[0]) {
                icon_draw(a, cr, it->icon, 16.0, lx, cy + 5.0);
                lx += 22.0;
            }
            text_draw(cr, it->label, 13, 400, col, 0.97,
                      lx, cy + 5.0, ALIGN_LEFT, 0.0);
            if (it->shortcut[0])
                text_draw(cr, it->shortcut, 11, 400, C_FAINT, 0.9,
                          right - rpad, cy + 6.0, ALIGN_RIGHT, 0.0);
            if (it->kind == 2) {
                rgba(cr, col, 0.9);
                double ax = right - rpad;
                cairo_move_to(cr, ax - 5.0, cy + 9.0);
                cairo_line_to(cr, ax, cy + 13.0);
                cairo_line_to(cr, ax - 5.0, cy + 17.0);
                cairo_close_path(cr);
                cairo_fill(cr);
            }
        }
        cy += hh;
    }
    cairo_restore(cr);

    if (m->max_scroll > 0) {
        int tx = m->w - 8, ty = 8, tw = 4, th = m->h - 16;
        if (th < 8) { ty = 2; th = m->h - 4; }
        rgba(cr, C_FG, 0.10);
        rounded_rect(cr, tx, ty, tw, th, 2.0);
        cairo_fill(cr);
        int thumb = (int)(th * (double)m->h / (double)m->content_h);
        if (thumb < 24) thumb = 24;
        if (thumb > th) thumb = th;
        double frac = m->max_scroll > 0
            ? (double)m->scroll / (double)m->max_scroll : 0.0;
        if (frac < 0.0) frac = 0.0;
        if (frac > 1.0) frac = 1.0;
        int y = ty + (int)((double)(th - thumb) * frac);
        rgba(cr, C_ACCENT, 0.75);
        rounded_rect(cr, tx, y, tw, thumb, 2.0);
        cairo_fill(cr);
    }

    cairo_destroy(cr);
    cairo_surface_flush(surf);
    cairo_surface_destroy(surf);
}

/* ------------------------------------------------------------------ */
/*  Wayland backend: buffers and painting                              */
/* ------------------------------------------------------------------ */

#define NBUFS 4
#define MAX_OUTPUTS 8
#define BTN_LEFT 0x110
#define BTN_RIGHT 0x111

static int create_anon_file(size_t size)
{
    int fd = memfd_create("jtfiles", MFD_CLOEXEC);
    if (fd >= 0) {
        if (ftruncate(fd, (off_t)size) == 0) return fd;
        close(fd);
    }
    const char *dir = getenv("XDG_RUNTIME_DIR");
    char path[512];
    snprintf(path, sizeof path, "%s/jtfiles-XXXXXX", (dir && *dir) ? dir : "/tmp");
    fd = mkstemp(path);
    if (fd < 0) return -1;
    unlink(path);
    if (ftruncate(fd, (off_t)size) < 0) { close(fd); return -1; }
    return fd;
}

static void shm_buffer_destroy(ShmBuf *b)
{
    if (b->buffer) { wl_buffer_destroy(b->buffer); b->buffer = NULL; }
    if (b->data) { munmap(b->data, b->size); b->data = NULL; }
    b->size = 0;
    b->width = b->height = 0;
    b->busy = b->retired = 0;
    b->owner = NULL;
}

static void buffer_release(void *data, struct wl_buffer *buffer)
{
    (void)buffer;
    ShmBuf *b = data;
    int retired = b->retired;
    Menu *owner = retired ? b->owner : NULL;
    b->busy = 0;
    if (!retired) return;
    shm_buffer_destroy(b);
    if (owner && owner->pending_bufs > 0 && --owner->pending_bufs == 0)
        menu_retired_drop(owner);
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

static int shm_buffer_create(App *a, ShmBuf *b, int w, int h)
{
    if (w <= 0 || h <= 0 || w > INT32_MAX / 4) return -1;
    int stride = w * 4;
    size_t size = (size_t)stride * (size_t)h;
    if (size > INT32_MAX) return -1;
    int fd = create_anon_file(size);
    if (fd < 0) return -1;
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return -1; }
    struct wl_shm_pool *pool = wl_shm_create_pool(a->shm, fd, (int32_t)size);
    if (!pool) { munmap(data, size); close(fd); return -1; }
    b->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride,
                                          WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (!b->buffer) { munmap(data, size); return -1; }
    b->data = data;
    b->size = size;
    b->width = w;
    b->height = h;
    b->busy = b->retired = 0;
    wl_buffer_add_listener(b->buffer, &buffer_listener, b);
    return 0;
}

static ShmBuf *next_buffer(App *a, ShmBuf *bufs, int count, int w, int h)
{
    for (int i = 0; i < count; i++) {
        ShmBuf *b = &bufs[i];
        if (b->buffer && !b->busy && !b->retired &&
            b->width == w && b->height == h) return b;
    }
    for (int i = 0; i < count; i++) {
        ShmBuf *b = &bufs[i];
        if (!b->buffer && shm_buffer_create(a, b, w, h) == 0) return b;
    }
    for (int i = 0; i < count; i++) {
        ShmBuf *b = &bufs[i];
        if (b->buffer && !b->busy && !b->retired) {
            shm_buffer_destroy(b);
            if (shm_buffer_create(a, b, w, h) == 0) return b;
        }
    }
    return NULL;
}

static void frame_done_common(struct wl_callback *cb, struct wl_callback **slot)
{
    if (*slot == cb) *slot = NULL;
    wl_callback_destroy(cb);
}

static void frame_done_app(void *data, struct wl_callback *cb, uint32_t time)
{
    (void)time;
    App *a = data;
    frame_done_common(cb, &a->frame_cb);
    /* The callback's only job is to wake the event loop at presentation time.
     * Animation stepping happens in the main loop before the next paint;
     * ticking here made every input change paint one stale frame first. */
}

static const struct wl_callback_listener frame_listener_app = {
    .done = frame_done_app,
};

static void frame_done_menu(void *data, struct wl_callback *cb, uint32_t time)
{
    (void)time;
    Menu *m = data;
    frame_done_common(cb, &m->frame_cb);
}

static const struct wl_callback_listener frame_listener_menu = {
    .done = frame_done_menu,
};

static void request_frame_common(struct wl_surface *surface,
                                 struct wl_callback **slot,
                                 const struct wl_callback_listener *listener,
                                 void *data)
{
    if (!surface || *slot) return;
    struct wl_callback *cb = wl_surface_frame(surface);
    if (!cb) return;
    *slot = cb;
    wl_callback_add_listener(cb, listener, data);
}

static void request_frame_app(App *a)
{
    request_frame_common(a->surface, &a->frame_cb, &frame_listener_app, a);
}

static void request_frame_menu(Menu *m)
{
    request_frame_common(m->surface, &m->frame_cb, &frame_listener_menu, m);
}

static int app_draw(App *a)
{
    if (!a->configured || !a->surface || !a->shm) return 0;
    double wd = a->WIN_W * a->scale, hd = a->WIN_H * a->scale;
    if (!(wd >= 1.0 && hd >= 1.0 && wd <= 16384.0 && hd <= 16384.0)) return 0;
    int w = (int)lround(wd), h = (int)lround(hd);
    ShmBuf *b = next_buffer(a, a->bufs, NBUFS, w, h);
    if (!b) return 0;

    cairo_surface_t *surf = cairo_image_surface_create_for_data(
        b->data, CAIRO_FORMAT_ARGB32, w, h, w * 4);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return 0;
    }
    /* The background gradient is fully opaque, so it doubles as the clear:
     * no separate SOURCE fill. Cached by size (see bg_gradient_paint). */
    cairo_t *cr = cairo_create(surf);
    bg_gradient_paint(cr, a->scale);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_scale(cr, a->scale, a->scale);

    /* One paint = one thumbnail working-set generation.  See thumbnail_get(). */
    a->thumb_frame++;
    a->thumb_queued_this_frame = 0;

    draw_toolbar(a, cr);
    draw_sidebar(a, cr);
    draw_files(a, cr);
    draw_scrollbar(a, cr);
    draw_status(a, cr);
    if (a->dialog.type == 5) {
        double ox, oy;
        default_dialog_origin(a, &ox, &oy);
        draw_dialog_content(a, cr, ox, oy);
    }

    cairo_destroy(cr);
    cairo_surface_flush(surf);
    cairo_surface_destroy(surf);
    if (wl_surface_get_version(a->surface) >= 3)
        wl_surface_set_buffer_scale(a->surface, a->scale);
    wl_surface_attach(a->surface, b->buffer, 0, 0);
    /* Damage is in buffer (device-pixel) coordinates, not logical ones. */
    wl_surface_damage(a->surface, 0, 0, w, h);
    request_frame_app(a);
    wl_surface_commit(a->surface);
    b->busy = 1;
    return 1;
}

static int menu_draw(App *a, Menu *m)
{
    if (!m->surface || !m->configured || m->done) return 0;
    int w = (int)lround(m->w * a->scale);
    int h = (int)lround(m->h * a->scale);
    if (w <= 0 || h <= 0) return 0;
    ShmBuf *b = next_buffer(a, m->bufs, 2, w, h);
    if (!b) return 0;
    b->owner = m;
    menu_paint(a, m, b);
    if (wl_surface_get_version(m->surface) >= 3)
        wl_surface_set_buffer_scale(m->surface, a->scale);
    wl_surface_attach(m->surface, b->buffer, 0, 0);
    wl_surface_damage(m->surface, 0, 0, m->w, m->h);
    request_frame_menu(m);
    wl_surface_commit(m->surface);
    b->busy = 1;
    return 1;
}

static void icon_cache_clear(App *a)
{
    for (int i = 0; i < a->n_icons; i++) {
        if (a->icons[i].sf) cairo_surface_destroy(a->icons[i].sf);
        a->icons[i].sf = NULL;
        a->icons[i].name[0] = '\0';
        a->icons[i].px = 0;
        a->icons[i].used = 0;
    }
    a->n_icons = 0;
    a->icon_clock = 0;
}

static int menu_dirty_node(Menu *m, void *ctx)
{
    (void)ctx;
    m->dirty = 1;
    return 0;
}

/* Mark an open menu tree for repaint so its accent-colored rows refresh. */
static void menu_mark_dirty(Menu *m)
{
    menu_tree_walk(m, menu_dirty_node, NULL);
}

/* Invalidate everything that caches the accent colour. Used by explicit
 * accents and by each rainbow hue step. */
static void accent_visual_refresh(App *a)
{
    icon_cache_clear(a);
    a->dirty = 1;
    menu_mark_dirty(a->menu);
    a->xfer.dirty = 1;
}

/* Apply an accent change everywhere it is cached. Shared by the ctl socket
 * and by the config-file watcher so both paths behave identically. */
static void accent_propagate(App *a, unsigned rgb)
{
    /* An explicit colour must disable rainbow even when it happens to match
     * the hue currently being displayed. */
    if (!rainbow_mode && accent_rgb == rgb) return;
    accent_set(rgb);
    accent_visual_refresh(a);
}

/* Follow /etc/jt/accent.conf even when JTLab did not broadcast to us. The
 * mtime check keeps this cheap and avoids reloading on every loop pass. */
static void accent_conf_poll(App *a)
{
    if (accent_cli_override) return;
    struct stat st;
    if (stat(ACCENT_CONF_PATH, &st) != 0) return;
    if (accent_conf_mtime != 0 && st.st_mtime == accent_conf_mtime) return;
    accent_conf_mtime = st.st_mtime;

    /* Rainbow owns the accent. Consume the mtime change without adopting the
     * new colour, so "rainbow off" still restores the original base. */
    if (rainbow_mode) return;

    unsigned rgb;
    if (accent_read_conf(&rgb)) accent_propagate(a, rgb);
}

static void recalc_scale(App *a)
{
    if (a->fixed_scale) return;
    int s = 0;
    for (int i = 0; i < MAX_OUTPUTS; i++)
        if (a->outputs[i].output && a->outputs[i].entered &&
            a->outputs[i].scale > s) s = a->outputs[i].scale;
    if (s < 1) s = 1;
    if (s > 3) s = 3;
    if (s == a->scale) return;
    a->scale = s;
    icon_cache_clear(a);
    if (a->surface && wl_surface_get_version(a->surface) >= 3)
        wl_surface_set_buffer_scale(a->surface, s);
    for (int i = 0; i < NBUFS; i++) {
        ShmBuf *b = &a->bufs[i];
        if (!b->buffer) continue;
        if (b->busy) b->retired = 1;
        else shm_buffer_destroy(b);
    }
    a->dirty = 1;
}

/* ------------------------------------------------------------------ */
/*  Pointer and keyboard                                               */
/* ------------------------------------------------------------------ */

static Menu *menu_find_surface_r(Menu *m, struct wl_surface *s)
{
    if (!m) return NULL;
    if (m->surface == s) return m;
    for (int i = 0; i < m->n; i++) {
        Menu *r = menu_find_surface_r(m->items[i].sub, s);
        if (r) return r;
    }
    return NULL;
}

static void menu_clear_children(Menu *m)
{
    for (int i = 0; i < m->n; i++) {
        if (m->items[i].sub) {
            menu_close_rec(m->items[i].sub);
            m->items[i].sub = NULL;
        }
    }
}

static void update_cursor(App *a)
{
    if (!a->cursor_manager || !a->pointer) return;
    if (!a->cursor_device) {
        a->cursor_device = wp_cursor_shape_manager_v1_get_pointer(
            a->cursor_manager, a->pointer);
        if (!a->cursor_device) return;
        a->cursor_shape = 0;
        a->cursor_serial = 0;
        a->cursor_applied_serial = 0;
    }
    /* Keep the normal arrow everywhere in jtfiles. The compositor's own
     * pointer theme already provides the cursor; changing shapes via
     * wp_cursor_shape only made it flicker between arrow/hand/text/grab. */
    uint32_t shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    /* Cursor-shape needs the latest enter serial, not the button serial used
       by the popup grab. Re-send when either the shape or serial changes. */
    if (shape != a->cursor_shape ||
        a->cursor_applied_serial != a->cursor_serial) {
        wp_cursor_shape_device_v1_set_shape(a->cursor_device,
                                            a->cursor_serial, shape);
        a->cursor_shape = shape;
        a->cursor_applied_serial = a->cursor_serial;
    }
}

static void main_hover(App *a, double x, double y)
{
    int old_row = a->hover_row, old_btn = a->hover_btn, old_sb = a->sb_hover;
    int old_side = a->hover_side;
    a->hover_side = side_hover_slot(a, x, y);
    double sx, sy, sw, sh, sty, sth, sf;
    a->sb_hover = scrollbar_geom(a, &sx, &sy, &sw, &sh, &sty, &sth, &sf) &&
                  x >= sx - 5.0 && x <= sx + sw + 5.0 &&
                  y >= sy && y <= sy + sh;
    a->hover_btn = -1;
    if (y >= 0 && y < TOOLBAR_H && x >= 0 && x < 132) {
        if (x >= 12 && x < 42) a->hover_btn = 0;
        else if (x >= 50 && x < 80) a->hover_btn = 1;
        else if (x >= 88 && x < 118) a->hover_btn = 2;
    }
    if (y >= 12.0 && y < 43.0 &&
        (a->search_active || a->searching)) {
        double gx = a->WIN_W - 196.0;
        if (x >= gx && x < gx + 30.0) a->hover_btn = 5;
    }
    a->hover_row = -1;
    if (!a->sb_hover && x >= SIDEBAR_W && y >= file_top_y(a) &&
        y < a->WIN_H - STATUS_H) {
        if (a->view == VIEW_ICONS || a->view == VIEW_TILES) {
            int idx;
            if (icon_grid_hit(a, x, y, &idx)) a->hover_row = idx;
        } else {
            int r = (int)((y - file_top_y(a)) / list_row_h(a)) +
                    scroll_hit(a);
            if (r >= 0 && r < a->n_ents) a->hover_row = r;
        }
    }
    if (old_row != a->hover_row || old_btn != a->hover_btn ||
        old_sb != a->sb_hover || old_side != a->hover_side)
        a->dirty = 1;
}

static void dnd_begin(App *a);

static void pointer_enter(void *data, struct wl_pointer *pointer,
                          uint32_t serial, struct wl_surface *surface,
                          wl_fixed_t sx, wl_fixed_t sy)
{
    (void)pointer;
    App *a = data;
    a->pointer_serial = serial;
    a->cursor_serial = serial;
    a->pointer_x = wl_fixed_to_double(sx);
    a->pointer_y = wl_fixed_to_double(sy);
    a->pointer_surface = surface;
    a->pointer_menu = menu_find_surface_r(a->menu, surface);
    /* Check the dialog first: a stale menu pointer must never swallow input
     * meant for the default-app panel. */
    a->pointer_target = a->dialog.type && a->dlg.surface &&
                        surface == a->dlg.surface ? 3 :
                        surface == a->surface ? 1 :
                        (a->pointer_menu ? 2 : 0);
    if (a->pointer_menu) {
        a->pointer_menu->px = a->pointer_x;
        a->pointer_menu->py = a->pointer_y;
    }
    main_hover(a, a->pointer_x, a->pointer_y);
    a->dirty = 1;
    update_cursor(a);
}

static void pointer_leave(void *data, struct wl_pointer *pointer,
                          uint32_t serial, struct wl_surface *surface)
{
    (void)pointer; (void)serial; (void)surface;
    App *a = data;
    if (a->drag_select) {
        select_in_rect(a, a->drag_x0, a->drag_y0,
                       a->drag_x1, a->drag_y1, a->drag_add);
        a->drag_select = 0;
    }
    if (a->sb_drag) { a->sb_drag = 0; a->dirty = 1; }
    if (a->sb_hover) { a->sb_hover = 0; a->dirty = 1; }
    a->pointer_surface = NULL;
    a->pointer_target = 0;
    a->pointer_menu = NULL;
    a->hover_row = -1;
    a->hover_btn = -1;
    a->hover_side = -1;
    a->dirty = 1;
    update_cursor(a);
}

static void pointer_motion(void *data, struct wl_pointer *pointer,
                           uint32_t time, wl_fixed_t sx, wl_fixed_t sy)
{
    (void)pointer; (void)time;
    App *a = data;
    a->pointer_x = wl_fixed_to_double(sx);
    a->pointer_y = wl_fixed_to_double(sy);
    if (a->dialog.type == 5) { update_cursor(a); return; }
    if (a->pointer_target == 3) { update_cursor(a); return; }
    if (a->dnd_pending && a->pointer_target == 1) {
        int dx = (int)a->pointer_x - a->dnd_press_x;
        int dy = (int)a->pointer_y - a->dnd_press_y;
        if (dx * dx + dy * dy >= 16) dnd_begin(a);
    }
    if (a->pointer_target == 2 && a->pointer_menu) {
        Menu *m = a->pointer_menu;
        m->px = a->pointer_x;
        m->py = a->pointer_y;
        int hit = menu_hit(m, a->pointer_x, a->pointer_y);
        if (hit != m->hover) {
            menu_clear_children(m);
            m->hover = hit;
            m->dirty = 1;
            /* Submenus are click-to-open; hover only changes selection and
             * menu_clear_children() closes any submenu we just left. */
        }
    } else if (a->pointer_target == 1) {
        if (a->sb_drag) {
            double sx, sy, sw, sh, sty, sth, sf;
            if (scrollbar_geom(a, &sx, &sy, &sw, &sh, &sty, &sth, &sf))
                scrollbar_set(a, (a->pointer_y - a->sb_grab - sy) /
                              (sh - sth));
            a->dirty = 1;
            update_cursor(a);
            return;
        }
        if (a->drag_select) {
            a->drag_x1 = a->pointer_x;
            a->drag_y1 = a->pointer_y;
            select_in_rect(a, a->drag_x0, a->drag_y0,
                           a->drag_x1, a->drag_y1, a->drag_add);
            a->dirty = 1;
        }
        main_hover(a, a->pointer_x, a->pointer_y);
    }
    update_cursor(a);
}

static void menu_activate_at(App *a, Menu *m, int idx)
{
    if (idx < 0 || idx >= m->n) return;
    MenuItem *it = &m->items[idx];
    if (!it->enabled) return;
    if (it->kind == 2) {
        if (it->sub) menu_close_rec(it->sub);
        it->sub = NULL;
        menu_build_sub(a, m, idx, a->pointer_serial);
        return;
    }
    int id = it->id;
    menu_close_tree(a);
    action_activate(a, id);
}

static void dialog_choice_move(App *a, int delta)
{
    Dialog *d = &a->dialog;
    if (d->type != 5 || d->nchoices <= 0) return;
    int sel = d->selected + delta;
    if (sel < 0) sel = 0;
    if (sel >= d->nchoices) sel = d->nchoices - 1;
    d->selected = sel;
    if (sel < d->first) d->first = sel;
    if (sel >= d->first + APP_CHOICE_ROWS)
        d->first = sel - APP_CHOICE_ROWS + 1;
    int max_first = d->nchoices > APP_CHOICE_ROWS ?
                    d->nchoices - APP_CHOICE_ROWS : 0;
    if (d->first > max_first) d->first = max_first;
    if (d->first < 0) d->first = 0;
    dialog_content_changed(a);
}

static void dialog_click(App *a, double x, double y)
{
    Dialog *d = &a->dialog;
    double w = 460.0, h = (double)dialog_height(d->type);
    /* The dialog is its own toplevel, so x/y are already local to it. */
    double by = h - 48.0;
    if (y >= by && y < by + 32.0) {
        if (x >= w - 22.0 - 84.0 && x < w - 22.0) {
            dialog_commit(a);
            return;
        }
        if (x >= w - 22.0 - 84.0 * 2.0 - 8.0 &&
            x < w - 22.0 - 84.0 - 8.0) {
            dialog_clear(a);
            return;
        }
    }
    if (d->type == 5) {
        double lx = 22.0, ly = 84.0, lw = w - 44.0;
        double lh = APP_CHOICE_ROWS * 26.0 + 14.0;
        if (x >= lx && x <= lx + lw && y >= ly && y <= ly + lh) {
            int row = (int)((y - ly - 7.0) / 26.0);
            if (row >= 0 && row < APP_CHOICE_ROWS) {
                int idx = d->first + row;
                if (idx >= 0 && idx < d->nchoices) {
                    d->selected = idx;
                    dialog_content_changed(a);
                }
            }
        }
        return;
    }
    if (d->type != 3 && x >= 22.0 && x <= w - 22.0 &&
        y >= 84.0 && y <= 118.0) {
        d->cursor = (int)strlen(d->text);
        caret_reset(a);
        dialog_content_changed(a);
    }
}

static void main_click(App *a, uint32_t serial, double x, double y, int button)
{
    if (button != BTN_LEFT) return;

    if (y >= 12.0 && y < 43.0) {
        static const int ids[] = { A_GO_BACK, A_GO_FORWARD, A_MENU };
        for (int i = 0; i < 3; i++) {
            if (x >= 12.0 + i * 38.0 && x < 42.0 + i * 38.0) {
                action_activate(a, ids[i]);
                return;
            }
        }
        double sx = a->WIN_W - 156.0;
        if (a->search_active || a->searching) {
            /* The button beside the search box cancels the current search. */
            if (x >= sx - 40.0 && x < sx - 10.0) {
                search_stop(a);
                return;
            }
        } else {
            if (x >= sx - 76.0 && x < sx - 46.0) {
                action_activate(a, A_VIEW_DETAILS);
                return;
            }
            if (x >= sx - 40.0 && x < sx - 10.0) {
                action_activate(a, A_VIEW_ICONS);
                return;
            }
        }
        /* Clicking the search box clears it and leaves a blinking caret. */
        double bx = a->search_box_w > 0.0 ? a->search_box_x :
                    a->WIN_W - 156.0;
        double bw = a->search_box_w > 0.0 ? a->search_box_w : 144.0;
        if (x >= bx && x < bx + bw) {
            search_start(a);
            return;
        }
        double px = 132.0, pw = a->WIN_W - px - 248.0;
        if (pw < 120.0) pw = 120.0;
        if (x >= px && x < px + pw) {
            if (a->search_active) search_stop(a);
            a->editing_path = 1;
            a->path_cursor = (int)strlen(a->path_edit);
            caret_reset(a);
            a->dirty = 1;
            return;
        }
    }
    if (y < TOOLBAR_H) {
        if (a->toplevel && a->seat)
            xdg_toplevel_move(a->toplevel, a->seat, serial);
        return;
    }
    if (a->view != VIEW_ICONS && a->view != VIEW_TILES &&
        y >= TOOLBAR_H && y < TOOLBAR_H + COLHEAD_H) {
        if (a->view == VIEW_DETAILS || a->view == VIEW_LIST) {
            int id = -1;
            if (x >= SIDEBAR_W + 46.0 && x < SIDEBAR_W + 340.0) id = A_SORT_NAME;
            else if (x >= SIDEBAR_W + 340.0 && x < SIDEBAR_W + 560.0) id = A_SORT_DATE;
            else if (x >= SIDEBAR_W + 560.0 && x < a->WIN_W - 100.0) id = A_SORT_TYPE;
            else if (x >= a->WIN_W - 100.0) id = A_SORT_SIZE;
            if (id >= 0) {
                if (a->sort_by == id) a->sort_desc = !a->sort_desc;
                else a->sort_by = id;
                search_sort(a);
            }
        }
        return;
    }

    double sx, sy, sw, sh, sty, sth, sf;
    if (scrollbar_geom(a, &sx, &sy, &sw, &sh, &sty, &sth, &sf) &&
        x >= sx - 5.0 && x <= sx + sw + 5.0 && y >= sy && y <= sy + sh) {
        a->sb_drag = 1;
        a->sb_grab = (y >= sty && y < sty + sth) ? y - sty : sth / 2.0;
        scrollbar_set(a, (y - a->sb_grab - sy) / (sh - sth));
        return;
    }
    if (y >= a->WIN_H - STATUS_H) return;

    if (x < SIDEBAR_W) {
        a->sidebar_drive = -1;
        a->sidebar_drive_dev[0] = '\0';
        if (y >= a->drives_y0 && y < a->drives_y0 + a->n_drives * 40) {
            int idx = (y - a->drives_y0) / 40;
            if (idx >= 0 && idx < a->n_drives) {
                a->sidebar_drive = idx;
                Drive *d = &a->drives[idx];
                snprintf(a->sidebar_drive_dev, sizeof a->sidebar_drive_dev,
                         "%s", d->dev);
                if (d->mounted) navigate(a, d->mount, 1);
                else { a->ctx_kind = CTX_DRIVE; a->ctx_index = idx;
                       drive_job(a, d, 0); }
                a->dirty = 1;
            }
            return;
        }
        char places[8][PATH_MAX];
        int np = quick_access_places(places);
        int y0 = TOOLBAR_H + 30 - a->sidebar_scroll;
        int pos = (y - y0) / 28;
        int npl = a->n_favorites + np;
        if (pos >= 0 && pos < npl) {
            if (pos < a->n_favorites) navigate(a, a->favorites[pos], 1);
            else if (pos - a->n_favorites < np) {
                const char *target = places[pos - a->n_favorites];
                if (path_is_trash(target)) trash_ensure();
                navigate(a, target, 1);
            }
        }
        return;
    }

    if (a->view == VIEW_ICONS || a->view == VIEW_TILES) {
        int idx;
        if (icon_grid_hit(a, x, y, &idx)) {
            int ctrl = mod_active(a, XKB_MOD_NAME_CTRL);
            int shift = mod_active(a, XKB_MOD_NAME_SHIFT);
            double now = mono_sec();
            int dbl = idx == a->last_click_row &&
                      now - a->last_click_t < 0.45 && !ctrl && !shift;

            /* Pressing an already-selected icon starts a drag of the whole
             * selection; only double-click or a fresh click replaces it. */
            if (dbl) select_one(a, idx);
            else if (shift && a->anchor >= 0) select_range(a, idx);
            else if (ctrl) select_toggle(a, idx);
            else if (!a->selected[idx]) select_one(a, idx);
            else { a->sel = idx; a->anchor = idx; }

            a->ctx_kind = CTX_FILE;
            a->ctx_index = idx;
            if (dbl) action_activate(a, A_OPEN);
            a->last_click_row = idx;
            a->last_click_t = now;
            a->dirty = 1;
            return;
        }

        int ctrl = mod_active(a, XKB_MOD_NAME_CTRL);
        a->drag_select = 1;
        a->drag_add = ctrl;
        a->drag_x0 = a->drag_x1 = x;
        a->drag_y0 = a->drag_y1 = y;
        if (!ctrl) select_none(a);
        a->ctx_kind = CTX_BACKGROUND;
        a->ctx_index = -1;
        a->last_click_row = -1;
        a->dirty = 1;
        return;
    }

    int row = (int)((y - file_top_y(a)) / list_row_h(a)) + scroll_hit(a);
    if (row < 0 || row >= a->n_ents) return;
    int ctrl = mod_active(a, XKB_MOD_NAME_CTRL);
    int shift = mod_active(a, XKB_MOD_NAME_SHIFT);
    a->ctx_kind = CTX_FILE;
    a->ctx_index = row;
    double now = mono_sec();
    int dbl = row == a->last_click_row &&
              now - a->last_click_t < 0.45 && !ctrl && !shift;

    if (dbl) {
        select_one(a, row);
        action_activate(a, A_OPEN);
    } else if (shift && a->anchor >= 0) {
        select_range(a, row);
    } else if (ctrl) {
        select_toggle(a, row);
    } else if (!a->n_selected || !a->selected[row]) {
        select_one(a, row);
    } else {
        a->sel = row;
        a->anchor = row;
    }
    a->last_click_row = row;
    a->last_click_t = now;
    a->dirty = 1;
}

static void pointer_button(void *data, struct wl_pointer *pointer,
                           uint32_t serial, uint32_t time, uint32_t button,
                           uint32_t state)
{
    (void)pointer; (void)time;
    App *a = data;
    a->pointer_serial = serial;
    a->clip_serial = serial;

    if (state == WL_POINTER_BUTTON_STATE_RELEASED) {
        a->dnd_pending = 0;
        if (a->sb_drag) { a->sb_drag = 0; a->dirty = 1; return; }
        if (button == BTN_LEFT && a->drag_select) {
            select_in_rect(a, a->drag_x0, a->drag_y0,
                           a->drag_x1, a->drag_y1, a->drag_add);
            a->drag_select = 0;
            a->dirty = 1;
        }
        return;
    }
    if (state != WL_POINTER_BUTTON_STATE_PRESSED) return;

    /* Trust the surface the compositor says has focus over the cached enum.
     * Popup teardown can make the cached value stale at the exact moment a
     * newly opened dialog receives its first click. */
    int target = 0;
    Menu *pm = a->pointer_menu;
    if (a->pointer_surface) {
        if (a->dialog.type && a->dlg.surface &&
            a->pointer_surface == a->dlg.surface)
            target = 3;
        else if (a->pointer_surface == a->surface)
            target = 1;
        else {
            if (!pm && a->menu)
                pm = menu_find_surface_r(a->menu, a->pointer_surface);
            if (pm) target = 2;
        }
    }
    a->pointer_target = target;
    a->pointer_menu = pm;

    if (target == 2 && pm) {
        Menu *m = pm;
        /* Right/middle clicking the popup does nothing and leaves it open. */
        if (button != BTN_LEFT) return;
        int idx = menu_hit(m, m->px, m->py);
        if (idx < 0) {
            /* The grab delivers outside clicks to the popup surface. */
            menu_close_tree(a);
        } else {
            menu_activate_at(a, m, idx);
        }
        return;
    }
    if (target == 3) {
        if (button == BTN_LEFT && a->dialog.type)
            dialog_click(a, a->pointer_x, a->pointer_y);
        return;
    }
    if (a->menu && target == 1) {
        menu_close_tree(a);
        return;
    }
    if (target != 1) return;
    if (a->dialog.type == 5) {
        double ox, oy;
        default_dialog_origin(a, &ox, &oy);
        dialog_click(a, a->pointer_x - ox, a->pointer_y - oy);
        return;
    }
    /* Other dialogs are separate toplevels; ignore clicks that land on the
     * main window while one is open. */
    if (a->dialog.type) return;
    if (button == BTN_RIGHT) {
        a->ctx_kind = CTX_BACKGROUND;
        a->ctx_index = -1;
        if (a->pointer_x < SIDEBAR_W) {
            if (a->pointer_y >= a->drives_y0 &&
                a->pointer_y < a->drives_y0 + a->n_drives * 40) {
                int d = (int)((a->pointer_y - a->drives_y0) / 40);
                if (d >= 0 && d < a->n_drives) {
                    a->ctx_kind = CTX_DRIVE;
                    a->ctx_index = d;
                    a->sidebar_drive = d;
                    snprintf(a->sidebar_drive_dev, sizeof a->sidebar_drive_dev,
                             "%s", a->drives[d].dev);
                }
            }
        } else if (a->pointer_y >= file_top_y(a) &&
                   a->pointer_y < a->WIN_H - STATUS_H) {
            if (a->view == VIEW_ICONS || a->view == VIEW_TILES) {
                int idx;
                if (icon_grid_hit(a, a->pointer_x, a->pointer_y, &idx)) {
                    a->ctx_kind = CTX_FILE;
                    a->ctx_index = idx;
                    if (!a->selected[idx]) select_one(a, idx);
                    else a->sel = idx;
                }
            } else {
                int r = (int)((a->pointer_y - file_top_y(a)) /
                              list_row_h(a)) + scroll_hit(a);
                if (r >= 0 && r < a->n_ents) {
                    a->ctx_kind = CTX_FILE;
                    a->ctx_index = r;
                    if (!a->selected[r]) select_one(a, r);
                    else a->sel = r;
                }
            }
        }
        menu_open_root(a, serial, (int)a->pointer_x, (int)a->pointer_y);
        return;
    }
    main_click(a, serial, a->pointer_x, a->pointer_y, button);
    if (button == BTN_LEFT && a->ctx_kind == CTX_FILE && a->ctx_index >= 0 &&
        a->pointer_x >= SIDEBAR_W && a->pointer_y >= file_top_y(a) &&
        a->pointer_y < a->WIN_H - STATUS_H) {
        a->dnd_pending = 1;
        a->dnd_press_x = (int)a->pointer_x;
        a->dnd_press_y = (int)a->pointer_y;
        a->dnd_press_serial = serial;
    }
}

static void pointer_axis(void *data, struct wl_pointer *pointer,
                         uint32_t time, uint32_t axis, wl_fixed_t value)
{
    (void)pointer; (void)time;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    App *a = data;
    double v = wl_fixed_to_double(value);
    int steps = (int)(v / 16.0);
    if (steps == 0) steps = v > 0 ? 1 : -1;
    /* A popup with the pointer grab owns the wheel while it is open. */
    if (a->pointer_target == 2 && a->pointer_menu) {
        menu_scroll_by(a->pointer_menu, steps * 26);
        return;
    }
    if (a->dialog.type == 5 &&
        (a->pointer_target == 1 || a->pointer_target == 3)) {
        dialog_choice_move(a, steps);
        return;
    }
    if (a->pointer_x < SIDEBAR_W) {
        a->sidebar_scroll += steps * 12;
        if (a->sidebar_scroll < 0) a->sidebar_scroll = 0;
        /* Match draw_sidebar(): rows are 28px, drives are 40px, and there
         * are two section headers. Otherwise extra drives cannot be
         * reached by wheeling the sidebar. */
        int nf = a->n_favorites > 24 ? 24 : a->n_favorites;
        char places[8][PATH_MAX];
        int np = quick_access_places(places);
        int content = (int)TOOLBAR_H + 12 + 22 + (nf + np) * 28 +
                      12 + 18 + a->n_drives * 40 + 8;
        int max = content - (int)(a->WIN_H - STATUS_H);
        if (max < 0) max = 0;
        if (a->sidebar_scroll > max) a->sidebar_scroll = max;
    } else if (a->view == VIEW_ICONS || a->view == VIEW_TILES) {
        IconGrid g;
        icon_grid(a, &g);
        a->scroll_max = icon_scroll_max(a, &g);

        int row = a->scroll / g.cols;
        if (row < 0) row = 0;
        row += steps;
        int max_row = a->scroll_max / g.cols;
        if (row < 0) row = 0;
        if (row > max_row) row = max_row;
        a->scroll = row * g.cols;
    } else {
        a->scroll_max = list_scroll_max(a);
        a->scroll += steps * 3;
        if (a->scroll < 0) a->scroll = 0;
        if (a->scroll > a->scroll_max) a->scroll = a->scroll_max;
    }
    a->dirty = 1;
}

static void pointer_frame(void *data, struct wl_pointer *pointer)
{
    (void)data; (void)pointer;
}

static void pointer_axis_source(void *data, struct wl_pointer *pointer,
                                uint32_t source)
{
    (void)data; (void)pointer; (void)source;
}

static void pointer_axis_stop(void *data, struct wl_pointer *pointer,
                              uint32_t time, uint32_t axis)
{
    (void)data; (void)pointer; (void)time; (void)axis;
}

static void pointer_axis_discrete(void *data, struct wl_pointer *pointer,
                                  uint32_t axis, int32_t discrete)
{
    (void)data; (void)pointer; (void)axis; (void)discrete;
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter, .leave = pointer_leave, .motion = pointer_motion,
    .button = pointer_button, .axis = pointer_axis, .frame = pointer_frame,
    .axis_source = pointer_axis_source, .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
};

static void line_edit(App *a, char *buf, size_t cap, int *cur,
                      xkb_keysym_t sym, uint32_t keycode)
{
    size_t len = strlen(buf);
    int changed = 0;
    if (*cur < 0) *cur = 0;
    if (*cur > (int)len) *cur = (int)len;
    if (sym == XKB_KEY_BackSpace) {
        if (*cur > 0) {
            memmove(buf + *cur - 1, buf + *cur, len - (size_t)*cur + 1);
            (*cur)--;
            changed = 1;
        }
    } else if (sym == XKB_KEY_Delete) {
        if (*cur < (int)len) {
            memmove(buf + *cur, buf + *cur + 1, len - (size_t)*cur);
            changed = 1;
        }
    } else if (sym == XKB_KEY_Left) {
        if (*cur > 0) { (*cur)--; changed = 1; }
    } else if (sym == XKB_KEY_Right) {
        if (*cur < (int)len) { (*cur)++; changed = 1; }
    } else if (sym == XKB_KEY_Home) {
        if (*cur != 0) { *cur = 0; changed = 1; }
    } else if (sym == XKB_KEY_End) {
        if (*cur != (int)len) { *cur = (int)len; changed = 1; }
    } else {
        char txt[8];
        int n = xkb_state_key_get_utf8(a->xkb_state, keycode + 8,
                                       txt, sizeof txt - 1);
        if (n > 0 && (unsigned char)txt[0] >= 0x20 &&
            (size_t)*cur + (size_t)n < cap) {
            txt[n] = '\0';
            memmove(buf + *cur + n, buf + *cur, len - (size_t)*cur + 1);
            memcpy(buf + *cur, txt, (size_t)n);
            *cur += n;
            changed = 1;
        }
    }
    if (changed) caret_reset(a);
    a->dirty = 1;
}

static void menu_key(App *a, xkb_keysym_t sym)
{
    if (!a->menu) return;
    Menu *m = a->menu;
    Menu *parent = NULL;
    /* descend into the open submenu when arrow keys are used there */
    for (int depth = 0; depth < 4; depth++) {
        Menu *child = NULL;
        for (int i = 0; i < m->n; i++) if (m->items[i].sub) child = m->items[i].sub;
        if (!child) break;
        parent = m;
        m = child;
    }
    if (sym == XKB_KEY_Escape) { menu_close_tree(a); return; }
    if (sym == XKB_KEY_Left && parent) {
        /* Close the submenu through its parent so every dangling sub pointer
         * is cleared, including when several nested levels are open. */
        menu_clear_children(parent);
        return;
    }
    if (sym == XKB_KEY_Down || sym == XKB_KEY_Up) {
        int dir = sym == XKB_KEY_Down ? 1 : -1;
        int i = m->hover;
        for (int k = 0; k < m->n + 1; k++) {
            i += dir;
            if (i < 0) i = m->n - 1;
            if (i >= m->n) i = 0;
            if (m->items[i].kind != 1 && m->items[i].enabled) break;
        }
        if (m->hover != i) {
            menu_clear_children(m);
            m->hover = i;
            m->dirty = 1;
            menu_scroll_into_view(m, i);
        }
        return;
    }
    if (sym == XKB_KEY_Right) {
        if (m->hover >= 0 && m->items[m->hover].kind == 2 &&
            !m->items[m->hover].sub)
            menu_build_sub(a, m, m->hover, a->pointer_serial);
        return;
    }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        if (m->hover >= 0) menu_activate_at(a, m, m->hover);
    }
}

static void scroll_index_into_view(App *a, int idx);

static void select_move(App *a, int delta, int extend)
{
    if (a->n_ents <= 0) return;
    int cur = a->sel < 0 ? 0 : a->sel;
    int next = cur + delta;
    if (next < 0) next = 0;
    if (next >= a->n_ents) next = a->n_ents - 1;

    if (extend && a->anchor >= 0) select_range(a, next);
    else select_one(a, next);

    scroll_index_into_view(a, next);
    a->ctx_kind = CTX_FILE;
    a->ctx_index = next;
    a->dirty = 1;
}

static void scroll_index_into_view(App *a, int idx)
{
    if (idx < 0 || idx >= a->n_ents) return;
    a->scroll_max = view_scroll_max(a);
    if (a->view == VIEW_ICONS || a->view == VIEW_TILES) {
        IconGrid g;
        icon_grid(a, &g);

        int first_row = a->scroll / g.cols;
        int next_row = idx / g.cols;
        if (next_row < first_row) {
            first_row = next_row;
        } else if (next_row >= first_row + g.rows) {
            first_row = next_row - g.rows + 1;
        }
        int max_row = a->scroll_max / g.cols;
        if (first_row < 0) first_row = 0;
        if (first_row > max_row) first_row = max_row;
        a->scroll = first_row * g.cols;
    } else {
        int visible = (int)((a->WIN_H - file_top_y(a) - STATUS_H) /
                            list_row_h(a));
        if (visible < 1) visible = 1;
        if (idx < a->scroll) a->scroll = idx;
        if (idx >= a->scroll + visible) a->scroll = idx - visible + 1;
    }
    if (a->scroll < 0) a->scroll = 0;
    if (a->scroll > a->scroll_max) a->scroll = a->scroll_max;
}

/* Apply a --select request after navigate().  The first configure can change
 * the window size (and therefore the icon grid), so main() calls this again
 * once the final geometry is known. */
static void apply_pending_select(App *a)
{
    if (!a->pending_select[0]) return;
    for (int i = 0; i < a->n_ents; i++) {
        if (strcmp(a->ents[i].name, a->pending_select)) continue;
        select_one(a, i);
        scroll_index_into_view(a, i);
        a->dirty = 1;
        return;
    }
}

/* One key action, shared by real key presses and client-side repeats. */
static void keyboard_key_apply(App *a, xkb_keysym_t sym, uint32_t key,
                               int ctrl, int alt, int shift)
{
    if (a->menu) { menu_key(a, sym); return; }

    if (a->dialog.type == 5) {
        if (sym == XKB_KEY_Escape) dialog_clear(a);
        else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter)
            dialog_commit(a);
        else if (sym == XKB_KEY_Up) dialog_choice_move(a, -1);
        else if (sym == XKB_KEY_Down) dialog_choice_move(a, 1);
        else if (sym == XKB_KEY_Home) dialog_choice_move(a, -a->dialog.nchoices);
        else if (sym == XKB_KEY_End) dialog_choice_move(a, a->dialog.nchoices);
        return;
    }
    if (a->dialog.type) {
        if (sym == XKB_KEY_Escape) {
            dialog_clear(a);
        }
        else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
            if (a->dialog.type == 3) dialog_clear(a);
            else dialog_commit(a);
            a->dirty = 1;
        } else if (a->dialog.type != 3) {
            line_edit(a, a->dialog.text, sizeof a->dialog.text,
                      &a->dialog.cursor, sym, key);
            dialog_content_changed(a);
        }
        return;
    }

    /* Handle focus-changing shortcuts before the search field gets the key,
     * otherwise Ctrl+L/Ctrl+F would be inserted as text. */
    if (ctrl && sym == XKB_KEY_f) {
        if (a->searching) { a->searching = 0; a->dirty = 1; }
        else search_start(a);
        return;
    }
    if (ctrl && sym == XKB_KEY_l) {
        if (a->search_active) search_stop(a);
        a->editing_path = 1;
        a->path_cursor = (int)strlen(a->path_edit);
        caret_reset(a);
        a->dirty = 1;
        return;
    }

    if (a->searching) {
        if (ctrl || alt) return;
        if (sym == XKB_KEY_Escape) { search_stop(a); return; }
        if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
            int idx = a->sel >= 0 && a->sel < a->n_ents ? a->sel :
                      (a->n_ents > 0 ? 0 : -1);
            if (idx >= 0) {
                select_one(a, idx);
                a->ctx_kind = CTX_FILE;
                a->ctx_index = idx;
                action_activate(a, A_OPEN);
            }
            return;
        }
        /* Up/Down move through results; line_edit keeps Left/Right/Home/End. */
        if (sym == XKB_KEY_Down) { select_move(a, 1, shift); return; }
        if (sym == XKB_KEY_Up) { select_move(a, -1, shift); return; }
        char prev_query[sizeof a->search];
        snprintf(prev_query, sizeof prev_query, "%s", a->search);
        line_edit(a, a->search, sizeof a->search, &a->search_cursor,
                  sym, key);
        if (strcmp(prev_query, a->search))
            search_build(a, a->search);
        caret_reset(a);
        return;
    }
    if (a->editing_path) {
        if (sym == XKB_KEY_Escape) { a->editing_path = 0; a->dirty = 1; }
        else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
            a->editing_path = 0;
            navigate(a, a->path_edit, 1);
            snprintf(a->path_edit, sizeof a->path_edit, "%s", a->cwd);
        } else line_edit(a, a->path_edit, sizeof a->path_edit,
                         &a->path_cursor, sym, key);
        return;
    }

    if (sym == XKB_KEY_Escape || sym == XKB_KEY_q) { a->quit = 1; return; }
    if (ctrl && sym == XKB_KEY_c) { action_activate(a, A_COPY); return; }
    if (ctrl && sym == XKB_KEY_x) { action_activate(a, A_CUT); return; }
    if (ctrl && sym == XKB_KEY_v) { action_activate(a, A_PASTE); return; }
    if (ctrl && sym == XKB_KEY_a) { action_activate(a, A_SELECT_ALL); return; }
    if (ctrl && sym == XKB_KEY_h) { action_activate(a, A_HIDDEN); return; }
    if (ctrl && sym == XKB_KEY_e) {
        int list_on = a->view == VIEW_LIST || a->view == VIEW_DETAILS;
        action_activate(a, list_on ? A_VIEW_ICONS : A_VIEW_DETAILS);
        return;
    }
    if (alt && sym == XKB_KEY_Left) { go_hist(a, -1); return; }
    if (alt && sym == XKB_KEY_Right) { go_hist(a, 1); return; }
    if (sym == XKB_KEY_BackSpace) { action_activate(a, A_GO_UP); return; }
    if (sym == XKB_KEY_Delete || sym == XKB_KEY_KP_Delete) {
        if (shift) action_activate(a, A_DELETE_PERMANENT);
        else if (path_is_trash(a->cwd)) action_activate(a, A_RESTORE);
        else action_activate(a, A_DELETE);
        return;
    }
    if (sym == XKB_KEY_F2) { action_activate(a, A_RENAME); return; }
    if (sym == XKB_KEY_F5) { action_activate(a, A_REFRESH); return; }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        if (a->n_ents && a->sel >= 0) {
            a->ctx_kind = CTX_FILE;
            a->ctx_index = a->sel;
            action_activate(a, A_OPEN);
        }
        return;
    }
    if (sym == XKB_KEY_Down) { select_move(a, 1, shift); return; }
    if (sym == XKB_KEY_Up) { select_move(a, -1, shift); return; }
    if (sym == XKB_KEY_Home) {
        if (a->n_ents) {
            if (shift && a->anchor >= 0) select_range(a, 0);
            else select_one(a, 0);
            a->scroll = 0;
            a->ctx_kind = CTX_FILE;
            a->ctx_index = 0;
            a->dirty = 1;
        }
        return;
    }
    if (sym == XKB_KEY_End) {
        if (a->n_ents) {
            int last = a->n_ents - 1;
            if (shift && a->anchor >= 0) select_range(a, last);
            else select_one(a, last);
            a->scroll_max = view_scroll_max(a);
            a->scroll = a->scroll_max;
            a->ctx_kind = CTX_FILE;
            a->ctx_index = last;
            a->dirty = 1;
        }
        return;
    }
}

static void keyboard_cancel_repeat(App *a)
{
    a->repeat_active = 0;
    a->repeat_key = 0;
}

static int key_has_text(App *a, uint32_t key)
{
    char txt[8];
    int n = a->xkb_state ? xkb_state_key_get_utf8(
        a->xkb_state, key + 8, txt, sizeof txt - 1) : 0;
    return n > 0 && (unsigned char)txt[0] >= 0x20;
}

/* Only repeat keys that are safe to repeat. Text fields get characters and
 * editing keys; the file list only repeats Up/Down (never Delete/Return). */
static int keyboard_repeatable(App *a, xkb_keysym_t sym, uint32_t key,
                               int ctrl, int alt)
{
    if (ctrl || alt || !a->xkb_state) return 0;
    if (sym == XKB_KEY_Escape || sym == XKB_KEY_Return ||
        sym == XKB_KEY_KP_Enter || sym == XKB_KEY_q || sym == XKB_KEY_Q ||
        sym == XKB_KEY_F2 || sym == XKB_KEY_F5) return 0;
    int editing_key = sym == XKB_KEY_BackSpace || sym == XKB_KEY_Delete ||
                      sym == XKB_KEY_KP_Delete || sym == XKB_KEY_Left ||
                      sym == XKB_KEY_Right || sym == XKB_KEY_Up ||
                      sym == XKB_KEY_Down || sym == XKB_KEY_Home ||
                      sym == XKB_KEY_End;
    if (a->dialog.type || a->searching || a->editing_path)
        return editing_key || key_has_text(a, key);
    return sym == XKB_KEY_Up || sym == XKB_KEY_Down;
}

static void keyboard_repeat_tick(App *a)
{
    if (!a->repeat_active || !a->xkb_state) return;
    double now = mono_sec();
    if (now < a->repeat_at) return;
    if (!keyboard_repeatable(a, a->repeat_sym, a->repeat_key,
                             a->repeat_ctrl, a->repeat_alt)) {
        keyboard_cancel_repeat(a);
        return;
    }
    keyboard_key_apply(a, a->repeat_sym, a->repeat_key,
                       a->repeat_ctrl, a->repeat_alt, a->repeat_shift);
    double period = a->repeat_rate > 0.0 ? 1.0 / a->repeat_rate : 0.02;
    a->repeat_at += period;
    if (a->repeat_at < now) a->repeat_at = now + period; /* long stall */
}

static void keyboard_key(void *data, struct wl_keyboard *keyboard,
                         uint32_t serial, uint32_t time, uint32_t key,
                         uint32_t state)
{
    (void)keyboard; (void)time;
    App *a = data;
    a->clip_serial = serial;
    if (a->xkb_state) {
        dnd_modifiers_snapshot(a);
        dnd_source_update_actions(a);
        dnd_offer_update_actions(a);
    }
    if (state == WL_KEYBOARD_KEY_STATE_RELEASED) {
        if (a->repeat_active && a->repeat_key == key)
            keyboard_cancel_repeat(a);
        return;
    }
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !a->xkb_state) return;
    /* A transfer runs in a child process; keep navigation and shortcuts live
     * while it copies. Starting a second transfer is still blocked separately
     * in do_paste(). */
    xkb_keysym_t sym = xkb_state_key_get_one_sym(a->xkb_state, key + 8);
    int ctrl = xkb_state_mod_name_is_active(a->xkb_state, XKB_MOD_NAME_CTRL,
                                            XKB_STATE_MODS_DEPRESSED) > 0;
    int alt = xkb_state_mod_name_is_active(a->xkb_state, XKB_MOD_NAME_ALT,
                                           XKB_STATE_MODS_DEPRESSED) > 0;
    int shift = xkb_state_mod_name_is_active(a->xkb_state, XKB_MOD_NAME_SHIFT,
                                             XKB_STATE_MODS_DEPRESSED) > 0;

    keyboard_key_apply(a, sym, key, ctrl, alt, shift);

    if (keyboard_repeatable(a, sym, key, ctrl, alt)) {
        a->repeat_key = key;
        a->repeat_sym = sym;
        a->repeat_ctrl = ctrl;
        a->repeat_alt = alt;
        a->repeat_shift = shift;
        a->repeat_active = 1;
        a->repeat_at = mono_sec() +
                       (a->repeat_delay > 0.0 ? a->repeat_delay : 0.25);
    } else {
        keyboard_cancel_repeat(a);
    }
}

/* ------------------------------------------------------------------ */
/*  Protocol listeners                                                 */
/* ------------------------------------------------------------------ */

static void shm_format(void *data, struct wl_shm *shm, uint32_t format)
{
    (void)shm;
    App *a = data;
    if (format == WL_SHM_FORMAT_ARGB8888) a->has_argb = 1;
}

static const struct wl_shm_listener shm_listener = { .format = shm_format };

static void wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_listener = { .ping = wm_ping };

static void xdg_configure(void *data, struct xdg_surface *xs, uint32_t serial)
{
    (void)data;
    xdg_surface_ack_configure(xs, serial);
    App *a = data;
    a->configured = 1;
    a->dirty = 1;
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *t,
                               int32_t width, int32_t height,
                               struct wl_array *states)
{
    (void)t;
    App *a = data;
    int max = 0, full = 0;
    uint32_t *st;
    wl_array_for_each(st, states) {
        if (*st == XDG_TOPLEVEL_STATE_MAXIMIZED) max = 1;
        else if (*st == XDG_TOPLEVEL_STATE_FULLSCREEN) full = 1;
    }
    int was_max = a->state_maximized;
    a->state_maximized = max;

    if (!max && !full && was_max && a->state_w > 0 && a->state_h > 0) {
        /* Leaving maximized: reapply the size we had before maximizing.
           The compositor may report the maximized frame size here (or 0x0),
           which would otherwise leave the window at full-screen dimensions
           after restoring a session that was saved while maximized. */
        a->WIN_W = (double)a->state_w;
        a->WIN_H = (double)a->state_h;
    } else if (width > 0 && height > 0) {
        a->WIN_W = (double)width;
        a->WIN_H = (double)height;
        if (a->WIN_W < MIN_W) a->WIN_W = MIN_W;
        if (a->WIN_H < MIN_H) a->WIN_H = MIN_H;
        if (!max && !full) {
            a->state_w = (int)a->WIN_W;
            a->state_h = (int)a->WIN_H;
        }
    }
    /* Keep window geometry in sync on every configure, including restores
       and client-sized (0x0) configures, so the SSD frame matches. */
    if (a->xdg_surface)
        xdg_surface_set_window_geometry(a->xdg_surface, 0, 0,
                                        (int)a->WIN_W, (int)a->WIN_H);
    if (a->pending_select_stage == 1 && width > 0 && height > 0) {
        /* Initial selection used the restored/design size; re-evaluate the
         * scroll position now that the compositor's real size is known. */
        apply_pending_select(a);
        a->pending_select_stage = 2;
    }
    a->dirty = 1;
}

static void toplevel_close(void *data, struct xdg_toplevel *t)
{
    (void)t;
    App *a = data;
    a->quit = 1;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
};

static void deco_configure(void *data,
                           struct zxdg_toplevel_decoration_v1 *dec,
                           uint32_t mode)
{
    (void)data; (void)dec; (void)mode;
}

static const struct zxdg_toplevel_decoration_v1_listener deco_listener = {
    .configure = deco_configure,
};

/* ------------------------------------------------------------------ */
/*  Transfer progress window (a real xdg toplevel, themed like the app) */
/* ------------------------------------------------------------------ */

static const struct wl_surface_listener surface_listener;

/* Secondary windows keep their opening size.  Min/max already pins the edges;
 * also undo any maximize/fullscreen state the compositor tries to apply. */
static void fixed_toplevel_reject_states(struct xdg_toplevel *t,
                                         struct wl_array *states)
{
    if (!t || !states) return;
    int32_t *state;
    wl_array_for_each(state, states) {
        if (*state == XDG_TOPLEVEL_STATE_MAXIMIZED)
            xdg_toplevel_unset_maximized(t);
        else if (*state == XDG_TOPLEVEL_STATE_FULLSCREEN)
            xdg_toplevel_unset_fullscreen(t);
    }
}

static void frame_done_xfer(void *data, struct wl_callback *cb, uint32_t time)
{
    (void)time;
    Transfer *x = data;
    frame_done_common(cb, &x->frame_cb);
}

static const struct wl_callback_listener frame_listener_xfer = {
    .done = frame_done_xfer,
};

static void request_frame_xfer(Transfer *x)
{
    request_frame_common(x->surface, &x->frame_cb, &frame_listener_xfer, x);
}

static void surface_configure_common(struct xdg_surface *xs, uint32_t serial,
                                     int *configured, int *dirty)
{
    xdg_surface_ack_configure(xs, serial);
    *configured = 1;
    *dirty = 1;
}

static void xfer_surface_configure(void *data, struct xdg_surface *xs,
                                   uint32_t serial)
{
    Transfer *x = data;
    surface_configure_common(xs, serial, &x->configured, &x->dirty);
}

static const struct xdg_surface_listener xfer_surface_listener = {
    .configure = xfer_surface_configure,
};

static void xfer_toplevel_configure(void *data, struct xdg_toplevel *t,
                                    int32_t width, int32_t height,
                                    struct wl_array *states)
{
    /* Transient windows are fixed-size: ignore any size proposed by a resize
     * configure and keep the dimensions we opened with. */
    (void)width; (void)height;
    fixed_toplevel_reject_states(t, states);
    Transfer *x = data;
    /* Keep the window geometry equal to the buffer so the SSD frame and the
     * themed content line up on every configure. */
    if (x->xdg_surface)
        xdg_surface_set_window_geometry(x->xdg_surface, 0, 0, x->w, x->h);
    x->dirty = 1;
}

static void xfer_toplevel_close(void *data, struct xdg_toplevel *t)
{
    (void)t;
    Transfer *x = data;
    if (x->app) status_set(x->app, "Transfer is still running");
    x->dirty = 1;
}

static const struct xdg_toplevel_listener xfer_toplevel_listener = {
    .configure = xfer_toplevel_configure,
    .close = xfer_toplevel_close,
};

static const struct zxdg_toplevel_decoration_v1_listener xfer_deco_listener = {
    .configure = deco_configure,
};

/* ------------------------------------------------------------------ */
/*  Dialog window (separate xdg toplevel, server-side decorations)      */
/* ------------------------------------------------------------------ */

static void frame_done_dialog(void *data, struct wl_callback *cb, uint32_t time)
{
    (void)time;
    DialogWin *d = data;
    frame_done_common(cb, &d->frame_cb);
}

static const struct wl_callback_listener frame_listener_dialog = {
    .done = frame_done_dialog,
};

static void request_frame_dialog(DialogWin *d)
{
    request_frame_common(d->surface, &d->frame_cb, &frame_listener_dialog, d);
}

static void dialog_surface_configure(void *data, struct xdg_surface *xs,
                                     uint32_t serial)
{
    DialogWin *d = data;
    surface_configure_common(xs, serial, &d->configured, &d->dirty);
}

static const struct xdg_surface_listener dialog_surface_listener = {
    .configure = dialog_surface_configure,
};

static void dialog_toplevel_configure(void *data, struct xdg_toplevel *t,
                                      int32_t width, int32_t height,
                                      struct wl_array *states)
{
    (void)width; (void)height;
    fixed_toplevel_reject_states(t, states);
    DialogWin *d = data;
    App *a = d->app;
    if (a->dialog.type)
        d->h = dialog_height(a->dialog.type);
    if (d->xdg_surface)
        xdg_surface_set_window_geometry(d->xdg_surface, 0, 0, d->w, d->h);
    d->dirty = 1;
    (void)t;
}

static void dialog_toplevel_close(void *data, struct xdg_toplevel *t)
{
    (void)t;
    DialogWin *d = data;
    dialog_clear(d->app);
}

static const struct xdg_toplevel_listener dialog_toplevel_listener = {
    .configure = dialog_toplevel_configure,
    .close = dialog_toplevel_close,
};

static void dialog_window_open(App *a)
{
    DialogWin *d = &a->dlg;
    if (!a->dialog.type || !a->compositor || !a->wm_base) return;
    d->app = a;
    /* A click that opened this dialog may have left the pointer routed to a
     * now-destroyed popup surface.  Clear it so the first click on the dialog
     * is delivered to the dialog itself. */
    a->pointer_target = 0;
    a->pointer_menu = NULL;
    d->w = 460;
    d->h = dialog_height(a->dialog.type);

    if (d->surface) {
        xdg_toplevel_set_title(d->toplevel, a->dialog.title);
        /* A reused dialog can switch between the short and tall layouts, so
         * re-assert the lock for its new fixed size. */
        xdg_toplevel_set_min_size(d->toplevel, d->w, d->h);
        xdg_toplevel_set_max_size(d->toplevel, d->w, d->h);
        xdg_surface_set_window_geometry(d->xdg_surface, 0, 0, d->w, d->h);
        d->dirty = 1;
        return;
    }

    d->surface = wl_compositor_create_surface(a->compositor);
    if (!d->surface) return;
    wl_surface_add_listener(d->surface, &surface_listener, a);

    d->xdg_surface = xdg_wm_base_get_xdg_surface(a->wm_base, d->surface);
    if (!d->xdg_surface) { dialog_window_close(a); return; }
    xdg_surface_add_listener(d->xdg_surface, &dialog_surface_listener, d);

    d->toplevel = xdg_surface_get_toplevel(d->xdg_surface);
    if (!d->toplevel) { dialog_window_close(a); return; }
    xdg_toplevel_add_listener(d->toplevel, &dialog_toplevel_listener, d);
    xdg_toplevel_set_title(d->toplevel, a->dialog.title);
    xdg_toplevel_set_app_id(d->toplevel, "jtfiles-dialog");
    /* Transient parent makes the compositor center the dialog over the file
     * manager and keep it above that window instead of behind it. */
    if (a->toplevel) xdg_toplevel_set_parent(d->toplevel, a->toplevel);
    xdg_toplevel_set_min_size(d->toplevel, d->w, d->h);
    xdg_toplevel_set_max_size(d->toplevel, d->w, d->h);
    xdg_surface_set_window_geometry(d->xdg_surface, 0, 0, d->w, d->h);

    if (a->deco_manager) {
        d->decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(
            a->deco_manager, d->toplevel);
        if (d->decoration)
            zxdg_toplevel_decoration_v1_set_mode(d->decoration,
                ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
    if (wl_surface_get_version(d->surface) >= 3 && a->scale > 0)
        wl_surface_set_buffer_scale(d->surface, a->scale);
    wl_surface_commit(d->surface);
    d->dirty = 1;
}

static void window_close_common(struct wl_surface **surface,
                                struct xdg_surface **xdg_surface,
                                struct xdg_toplevel **toplevel,
                                struct zxdg_toplevel_decoration_v1 **decoration,
                                struct wl_callback **frame_cb,
                                ShmBuf bufs[2], int *configured)
{
    if (*frame_cb) { wl_callback_destroy(*frame_cb); *frame_cb = NULL; }
    for (int i = 0; i < 2; i++) shm_buffer_destroy(&bufs[i]);
    if (*decoration) {
        zxdg_toplevel_decoration_v1_destroy(*decoration);
        *decoration = NULL;
    }
    if (*toplevel) { xdg_toplevel_destroy(*toplevel); *toplevel = NULL; }
    if (*xdg_surface) {
        xdg_surface_destroy(*xdg_surface);
        *xdg_surface = NULL;
    }
    if (*surface) { wl_surface_destroy(*surface); *surface = NULL; }
    *configured = 0;
}

static void dialog_window_close(App *a)
{
    DialogWin *d = &a->dlg;
    window_close_common(&d->surface, &d->xdg_surface, &d->toplevel,
                        &d->decoration, &d->frame_cb, d->bufs, &d->configured);
    d->dirty = 0;
}

static void dialog_window_draw(App *a)
{
    DialogWin *d = &a->dlg;
    if (!a->dialog.type || !d->configured || !d->surface || !a->shm) return;
    if (!d->dirty) return;
    int w = (int)lround((double)d->w * (double)a->scale);
    int h = (int)lround((double)d->h * (double)a->scale);
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return;
    ShmBuf *b = next_buffer(a, d->bufs, 2, w, h);
    if (!b) return;

    cairo_surface_t *surf;
    cairo_t *cr = shm_surface_begin(b, w, h, (double)a->scale, 0, C_BG,
                                    &surf);
    if (!cr) return;
    draw_dialog_content(a, cr, 0, 0);

    cairo_destroy(cr);
    cairo_surface_flush(surf);
    cairo_surface_destroy(surf);
    d->dirty = 0;
    if (wl_surface_get_version(d->surface) >= 3)
        wl_surface_set_buffer_scale(d->surface, a->scale);
    wl_surface_attach(d->surface, b->buffer, 0, 0);
    wl_surface_damage(d->surface, 0, 0, w, h);
    request_frame_dialog(d);
    wl_surface_commit(d->surface);
    b->busy = 1;
}

static void xfer_window_open(App *a)
{
    Transfer *x = &a->xfer;
    if (x->surface || !a->compositor || !a->wm_base) return;

    x->surface = wl_compositor_create_surface(a->compositor);
    if (!x->surface) return;
    wl_surface_add_listener(x->surface, &surface_listener, a);

    x->xdg_surface = xdg_wm_base_get_xdg_surface(a->wm_base, x->surface);
    if (!x->xdg_surface) { xfer_window_close(a); return; }
    xdg_surface_add_listener(x->xdg_surface, &xfer_surface_listener, x);

    x->toplevel = xdg_surface_get_toplevel(x->xdg_surface);
    if (!x->toplevel) { xfer_window_close(a); return; }
    xdg_toplevel_add_listener(x->toplevel, &xfer_toplevel_listener, x);
    xdg_toplevel_set_title(x->toplevel, xfer_title(x->op));
    xdg_toplevel_set_app_id(x->toplevel, "jtfiles-progress");
    /* Transient parent makes the compositor center the progress window over
     * the file manager and raise it above the app (and other windows). */
    if (a->toplevel) xdg_toplevel_set_parent(x->toplevel, a->toplevel);
    xdg_toplevel_set_min_size(x->toplevel, 520, 220);
    xdg_toplevel_set_max_size(x->toplevel, 520, 220);
    xdg_surface_set_window_geometry(x->xdg_surface, 0, 0, x->w, x->h);

    if (a->deco_manager) {
        x->decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(
            a->deco_manager, x->toplevel);
        if (x->decoration) {
            zxdg_toplevel_decoration_v1_add_listener(x->decoration,
                                                     &xfer_deco_listener, x);
            zxdg_toplevel_decoration_v1_set_mode(x->decoration,
                ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        }
    }
    if (wl_surface_get_version(x->surface) >= 3 && a->scale > 0)
        wl_surface_set_buffer_scale(x->surface, a->scale);
    wl_surface_commit(x->surface);
}

/* Fast copies finish before a progress window could be read.  Delay mapping
 * it briefly and skip it entirely if the worker is already done. */
#define XFER_WINDOW_DELAY 0.25

static void xfer_window_schedule(App *a)
{
    Transfer *x = &a->xfer;
    x->show_pending = 1;
    x->show_at = mono_sec() + XFER_WINDOW_DELAY;
}

static void xfer_window_maybe_open(App *a)
{
    Transfer *x = &a->xfer;
    if (!x->active || !x->show_pending) return;
    if (mono_sec() < x->show_at) return;
    x->show_pending = 0;
    xfer_window_open(a);
}

static void xfer_window_close(App *a)
{
    Transfer *x = &a->xfer;
    x->show_pending = 0;
    window_close_common(&x->surface, &x->xdg_surface, &x->toplevel,
                        &x->decoration, &x->frame_cb, x->bufs, &x->configured);
}

static void xfer_draw(App *a)
{
    Transfer *x = &a->xfer;
    if (!x->active || !x->configured || !x->surface || !a->shm) return;
    if (!x->dirty) return;
    double wd = (double)x->w * (double)a->scale;
    double hd = (double)x->h * (double)a->scale;
    if (!(wd >= 1.0 && hd >= 1.0 && wd <= 16384.0 && hd <= 16384.0)) return;
    int w = (int)lround(wd), h = (int)lround(hd);
    ShmBuf *b = next_buffer(a, x->bufs, 2, w, h);
    if (!b) return;

    cairo_surface_t *surf;
    cairo_t *cr = shm_surface_begin(b, w, h, (double)a->scale, 0, C_BG,
                                    &surf);
    if (!cr) return;

    /* Same dithered background gradient as the main window (see app_draw). */
    bg_gradient_fill(surf, w, h, C_BG_TOP, C_BG);

    glow_ensure();
    glow_paint(cr, g_ambient_glow, (double)x->w * 0.5, 60.0, 260.0);

    double pad = 18.0;
    ui_card_fill(cr, pad, pad, (double)x->w - pad * 2.0,
                 (double)x->h - pad * 2.0, 12.0);

    double left = pad + 20.0;
    double right = (double)x->w - left;
    double title_y = pad + 20.0;
    text_draw(cr, xfer_title(x->op),
              15, 600, C_FG, 0.98, left, title_y, ALIGN_LEFT, 0.2);

    char detail[NAME_MAX + 64];
    snprintf(detail, sizeof detail, "%s", x->current);
    ui_ellipsize(cr, detail, sizeof detail, 12, 400, right - left);
    text_draw(cr, detail, 12, 400, C_DIM, 0.9,
              left, title_y + 24.0, ALIGN_LEFT, 0.0);

    double bar_y = title_y + 52.0;
    double bar_w = right - left;
    rgba(cr, C_TRACK, 1.0);
    rounded_rect(cr, left, bar_y, bar_w, 8.0, 4.0);
    cairo_fill(cr);

    double frac = 0.0;
    if (x->total_bytes > 0 && x->bytes_done > 0)
        frac = (double)x->bytes_done / (double)x->total_bytes;
    else if (x->total_items > 0 && x->items_done > 0)
        frac = (double)x->items_done / (double)x->total_items;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    if (frac > 0.0) {
        cairo_pattern_t *fill = cairo_pattern_create_linear(left, bar_y,
                                                            left, bar_y + 8.0);
        cairo_pattern_add_color_stop_rgba(fill, 0, R_(C_ACCENT_HI),
            G_(C_ACCENT_HI), B_(C_ACCENT_HI), 1);
        cairo_pattern_add_color_stop_rgba(fill, 1, R_(C_ACCENT_LO),
            G_(C_ACCENT_LO), B_(C_ACCENT_LO), 1);
        cairo_set_source(cr, fill);
        rounded_rect(cr, left, bar_y, bar_w * frac, 8.0, 4.0);
        cairo_fill(cr);
        cairo_pattern_destroy(fill);
    }

    char counts[160];
    if (x->total_items > 0)
        snprintf(counts, sizeof counts, "%lld of %lld items",
                 x->items_done, x->total_items);
    else
        snprintf(counts, sizeof counts, "Preparing...");
    text_draw(cr, counts, 11, 400, C_DIM, 0.85,
              left, bar_y + 18.0, ALIGN_LEFT, 0.0);
    char pct[32];
    snprintf(pct, sizeof pct, "%.0f%%", frac * 100.0);
    text_draw(cr, pct, 11, 600, C_ACCENT, 0.95,
              right, bar_y + 18.0, ALIGN_RIGHT, 0.0);

    /* Live transfer speed and estimated time remaining (byte-based ops). */
    if ((x->op == XOP_COPY || x->op == XOP_MOVE) && x->speed > 0.0 &&
        x->total_bytes > 0 && x->bytes_done < x->total_bytes) {
        char spd[64], line[96];
        fmt_size(spd, sizeof spd, (off_t)x->speed);
        snprintf(line, sizeof line, "%s/s", spd);
        text_draw(cr, line, 11, 400, C_DIM, 0.85,
                  left, bar_y + 36.0, ALIGN_LEFT, 0.0);
        long long s = (long long)((double)(x->total_bytes - x->bytes_done) /
                                  x->speed + 0.5);
        char eta[64];
        if (s < 60)
            snprintf(eta, sizeof eta, "%llds left", s);
        else if (s < 3600)
            snprintf(eta, sizeof eta, "%lldm %llds left", s / 60, s % 60);
        else
            snprintf(eta, sizeof eta, "%lldh %lldm left",
                     s / 3600, (s % 3600) / 60);
        text_draw(cr, eta, 11, 400, C_DIM, 0.85,
                  right, bar_y + 36.0, ALIGN_RIGHT, 0.0);
    }

    text_draw(cr, "jtfiles", 10, 600, C_FAINT, 0.7,
              right, (double)x->h - pad - 15.0, ALIGN_RIGHT, 1.0);

    x->dirty = 0;
    cairo_destroy(cr);
    cairo_surface_flush(surf);
    cairo_surface_destroy(surf);

    if (wl_surface_get_version(x->surface) >= 3)
        wl_surface_set_buffer_scale(x->surface, a->scale);
    wl_surface_attach(x->surface, b->buffer, 0, 0);
    wl_surface_damage(x->surface, 0, 0, x->w, x->h);
    request_frame_xfer(x);
    wl_surface_commit(x->surface);
    b->busy = 1;
}

static void xfer_speed_update(Transfer *x)
{
    double now = mono_sec();
    if (x->speed_t0 <= 0.0) {
        x->speed_t0 = now;
        x->speed_bytes0 = (double)x->bytes_done;
        return;
    }
    double dt = now - x->speed_t0;
    if (dt < 0.25) return;
    double delta = (double)x->bytes_done - x->speed_bytes0;
    if (delta < 0.0) delta = 0.0;
    double inst = delta / dt;
    x->speed = x->speed > 0.0 ? x->speed * 0.65 + inst * 0.35 : inst;
    x->speed_t0 = now;
    x->speed_bytes0 = (double)x->bytes_done;
}

static void xfer_parse_line(App *a, char *line)
{
    Transfer *x = &a->xfer;
    int changed = 0;
    if (!strncmp(line, "T ", 2)) {
        long long items = 0, bytes = 0;
        if (sscanf(line + 2, "%lld %lld", &items, &bytes) == 2) {
            changed = x->total_items != items || x->total_bytes != bytes;
            x->total_items = items;
            x->total_bytes = bytes;
        }
    } else if (!strncmp(line, "N ", 2)) {
        changed = strcmp(x->current, line + 2) != 0;
        snprintf(x->current, sizeof x->current, "%s", line + 2);
    } else if (!strncmp(line, "B ", 2)) {
        long long bytes = 0;
        if (sscanf(line + 2, "%lld", &bytes) == 1) {
            changed = x->bytes_done != bytes;
            x->bytes_done = bytes;
        }
    } else if (!strncmp(line, "P ", 2)) {
        long long items = 0, bytes = 0;
        if (sscanf(line + 2, "%lld %lld", &items, &bytes) == 2) {
            changed = x->items_done != items || x->bytes_done != bytes;
            x->items_done = items;
            x->bytes_done = bytes;
        }
    } else if (!strncmp(line, "D ", 2)) {
        int done = 0, failed = 0;
        if (sscanf(line + 2, "%d %d", &done, &failed) == 2) {
            changed = x->done_items != done || x->failed != failed;
            x->done_items = done;
            x->failed = failed;
        }
    } else if (!strncmp(line, "R ", 2)) {
        snprintf(x->result_path, sizeof x->result_path, "%s", line + 2);
        changed = 0;
    } else {
        return;
    }
    if (line[0] == 'B' || line[0] == 'P') xfer_speed_update(x);
    /* Only the progress window depends on these fields; repainting the main
     * window for every byte counter was pure overhead. */
    if (changed) x->dirty = 1;
}

static void xfer_consume(App *a, int final)
{
    Transfer *x = &a->xfer;
    char *start = x->buf;
    size_t remaining = x->len;
    for (;;) {
        char *nl = memchr(start, '\n', remaining);
        if (!nl) break;
        *nl = '\0';
        xfer_parse_line(a, start);
        size_t used = (size_t)(nl - start) + 1;
        start += used;
        remaining -= used;
    }
    if (start != x->buf) {
        memmove(x->buf, start, remaining);
        x->len = remaining;
        x->buf[x->len] = '\0';
    }
    if (final && x->len > 0) {
        x->buf[x->len] = '\0';
        xfer_parse_line(a, x->buf);
        x->len = 0;
        x->buf[0] = '\0';
    }
}

static void xfer_finish(App *a, int code)
{
    Transfer *x = &a->xfer;
    int done = x->done_items > 0 ? x->done_items : (int)x->items_done;
    int failed = x->failed;
    if (code != 0 && failed == 0) failed = 1;
    if (code != 0) post_xfer_disarm(a);   /* cancelled: don't highlight partial output */
    int cut = x->cut;
    int op = x->op;
    int internal = x->internal;
    int removes = op == XOP_TRASH || op == XOP_DELETE || op == XOP_RESTORE;
    /* Reload only if this transfer changed the folder we are looking at.
     * Navigate elsewhere during a copy and the old code still did a full
     * rescan here, after the user had already moved on. */
    int refresh = ((cut || removes) && x->src_dir[0] &&
                   !strcmp(a->cwd, x->src_dir)) ||
                  (x->dst_dir[0] && !strcmp(a->cwd, x->dst_dir));
    char result_path[PATH_MAX];
    snprintf(result_path, sizeof result_path, "%s", x->result_path);

    if (x->fd >= 0) { close(x->fd); x->fd = -1; }
    if (x->pid > 0) {
        int status;
        waitpid(x->pid, &status, WNOHANG);
        x->pid = 0;
    }
    xfer_window_close(a);
    memset(x, 0, sizeof *x);
    x->fd = -1;

    const char *verb = op == XOP_MOVE ? "Moved" :
                       (op == XOP_TRASH ? "Trashed" :
                        (op == XOP_RESTORE ? "Restored" :
                         (op == XOP_DELETE ? "Deleted" :
                          (op == XOP_EXTRACT ? "Extracted" :
                           (op == XOP_COMPRESS ? "Compressed" : "Copied")))));
    if (failed)
        status_set(a, "%s %d item%s, %d failed", verb, done,
                   done == 1 ? "" : "s", failed);
    else if (op == XOP_TRASH)
        status_set(a, "Moved %d item%s to Trash", done,
                   done == 1 ? "" : "s");
    else if (op == XOP_DELETE)
        status_set(a, "Permanently deleted %d item%s", done,
                   done == 1 ? "" : "s");
    else if (op == XOP_EXTRACT)
        status_set(a, "Extracted %d item%s", done, done == 1 ? "" : "s");
    else if (op == XOP_COMPRESS)
        status_set(a, "Compressed %d item%s", done, done == 1 ? "" : "s");
    else
        status_set(a, "%s %d item%s", verb, done, done == 1 ? "" : "s");
    if (cut && !removes && !internal) {
        a->n_clip = 0;
        a->clip_cut = 0;
        a->clip_cache_valid = 0;
        /* The selection is now stale; give it up so other apps stop
         * offering a cut whose source files no longer exist. */
        clip_write_cancel_all(a);
        if (a->clip_source) {
            wl_data_source_destroy(a->clip_source);
            a->clip_source = NULL;
            if (a->data_device)
                wl_data_device_set_selection(a->data_device, NULL,
                                             a->clip_serial);
            wl_display_flush(a->display);
        }
    }
    if (refresh) {
        if ((op == XOP_EXTRACT || op == XOP_COMPRESS) && code == 0 && !failed && result_path[0]) {
            char rpaths[1][PATH_MAX];
            snprintf(rpaths[0], sizeof rpaths[0], "%s", result_path);
            post_xfer_arm(a, a->cwd, rpaths, 1);
        }
        dir_load(a, a->cwd);
    }
    a->dirty = 1;
}

static void xfer_poll(App *a)
{
    Transfer *x = &a->xfer;
    if (!x->active || x->pid <= 0) return;

    if (x->fd >= 0) {
        char buf[256];
        for (int budget = 32; budget > 0; budget--) {
            ssize_t n = read(x->fd, buf, sizeof buf);
            if (n > 0) {
                size_t room = sizeof x->buf - 1 - x->len;
                if ((size_t)n > room) n = (ssize_t)room;
                if (n > 0) {
                    memcpy(x->buf + x->len, buf, (size_t)n);
                    x->len += (size_t)n;
                    x->buf[x->len] = '\0';
                }
                continue;
            }
            if (n == 0) break;
            if (errno == EINTR) continue;
            break;
        }
    }

    xfer_consume(a, 0);

    int status = 0;
    pid_t ret = waitpid(x->pid, &status, WNOHANG);
    if (ret == 0) return;
    if (ret == x->pid && x->fd >= 0) {
        /* Drain anything still buffered after the child exited. */
        char tail[256];
        ssize_t n;
        while ((n = read(x->fd, tail, sizeof tail)) > 0) {
            size_t room = sizeof x->buf - 1 - x->len;
            if ((size_t)n > room) n = (ssize_t)room;
            if (n <= 0) break;
            memcpy(x->buf + x->len, tail, (size_t)n);
            x->len += (size_t)n;
            x->buf[x->len] = '\0';
        }
    }
    xfer_consume(a, 1);

    int code = 1;
    if (ret == x->pid) {
        if (WIFEXITED(status)) code = WEXITSTATUS(status);
    } else if (ret == (pid_t)-1 && errno == ECHILD) {
        code = x->failed ? 1 : 0;
    }
    xfer_finish(a, code);
}

static void output_geometry(void *data, struct wl_output *o, int32_t x,
                            int32_t y, int32_t pw, int32_t ph,
                            int32_t subpixel, const char *make,
                            const char *model, int32_t transform)
{
    (void)data; (void)o; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model; (void)transform;
}

static void output_mode(void *data, struct wl_output *o, uint32_t flags,
                        int32_t w, int32_t h, int32_t refresh)
{
    (void)data; (void)o; (void)flags; (void)w; (void)h; (void)refresh;
}

static void output_done(void *data, struct wl_output *o)
{
    (void)data; (void)o;
}

static void output_scale(void *data, struct wl_output *o, int32_t factor)
{
    (void)o;
    Output *out = data;
    if (factor < 1) factor = 1;
    out->scale = factor;
    if (out->entered) recalc_scale(out->app);
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry, .mode = output_mode,
    .done = output_done, .scale = output_scale,
};

static void surface_set_output_entered(App *a, struct wl_output *output,
                                       int entered)
{
    for (int i = 0; i < MAX_OUTPUTS; i++)
        if (a->outputs[i].output == output) a->outputs[i].entered = entered;
    recalc_scale(a);
}

static void surface_enter(void *data, struct wl_surface *surface,
                          struct wl_output *output)
{
    (void)surface;
    surface_set_output_entered(data, output, 1);
}

static void surface_leave(void *data, struct wl_surface *surface,
                          struct wl_output *output)
{
    (void)surface;
    surface_set_output_entered(data, output, 0);
}

static const struct wl_surface_listener surface_listener = {
    .enter = surface_enter, .leave = surface_leave,
};

static void keyboard_keymap(void *data, struct wl_keyboard *kb,
                            uint32_t format, int32_t fd, uint32_t size)
{
    (void)kb;
    App *a = data;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    struct xkb_keymap *km = xkb_keymap_new_from_string(
        a->xkb_ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1,
        XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (!km) return;
    struct xkb_state *st = xkb_state_new(km);
    if (!st) { xkb_keymap_unref(km); return; }
    xkb_state_unref(a->xkb_state);
    xkb_keymap_unref(a->xkb_keymap);
    a->xkb_keymap = km;
    a->xkb_state = st;
    keyboard_cancel_repeat(a);
}

static void keyboard_enter(void *data, struct wl_keyboard *kb,
                           uint32_t serial, struct wl_surface *surface,
                           struct wl_array *keys)
{
    (void)kb; (void)serial; (void)surface; (void)keys;
    keyboard_cancel_repeat(data);
}

static void keyboard_leave(void *data, struct wl_keyboard *kb,
                           uint32_t serial, struct wl_surface *surface)
{
    (void)kb; (void)serial; (void)surface;
    keyboard_cancel_repeat(data);
}

static void keyboard_modifiers(void *data, struct wl_keyboard *kb,
                               uint32_t serial, uint32_t dep, uint32_t lat,
                               uint32_t lock, uint32_t group)
{
    (void)kb; (void)serial;
    App *a = data;
    if (a->xkb_state)
        xkb_state_update_mask(a->xkb_state, dep, lat, lock, 0, 0, group);
    dnd_modifiers_snapshot(a);
    dnd_source_update_actions(a);
    dnd_offer_update_actions(a);
}

/* jtlabwc sends repeat_info but leaves key event generation to clients. */
static void keyboard_repeat(void *data, struct wl_keyboard *kb,
                            int32_t rate, int32_t delay)
{
    (void)kb;
    App *a = data;
    a->repeat_rate = rate > 0 ? (double)rate : 50.0;
    a->repeat_delay = delay > 0 ? (double)delay / 1000.0 : 0.25;
    if (a->repeat_active)
        a->repeat_at = mono_sec() + a->repeat_delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap, .enter = keyboard_enter,
    .leave = keyboard_leave, .key = keyboard_key,
    .modifiers = keyboard_modifiers, .repeat_info = keyboard_repeat,
};

/* ------------------------------------------------------------------ */
/*  Drag and drop (wl_data_device)                                     */
/* ------------------------------------------------------------------ */

static void path_to_uri(const char *path, char *out, size_t n)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    if (n < 9) { if (n) out[0] = 0; return; }
    memcpy(out, "file://", 7); j = 7;
    for (const unsigned char *p = (const unsigned char *)path;
         *p && j + 3 < n; p++) {
        if (isalnum(*p) || *p == '/' || *p == '-' || *p == '.' ||
            *p == '_' || *p == '~' || *p == ':') {
            out[j++] = (char)*p;
        } else {
            out[j++] = '%';
            out[j++] = hex[*p >> 4];
            out[j++] = hex[*p & 15];
        }
    }
    out[j] = 0;
}

static void uri_to_path(const char *uri, char *out, size_t n)
{
    if (!strncmp(uri, "file://", 7)) uri += 7;
    size_t j = 0;
    for (; *uri && *uri != '\r' && *uri != '\n' && j + 1 < n; uri++) {
        if (*uri == '%' && uri[1] && uri[2]) {
            int hi = hex_nibble(uri[1]), lo = hex_nibble(uri[2]);
            if (hi >= 0 && lo >= 0) {
                out[j++] = (char)(hi * 16 + lo);
                uri += 2;
                continue;
            }
        }
        out[j++] = *uri;
    }
    out[j] = 0;
}

static void dnd_write_all(int fd, const char *s, size_t len)
{
    while (len) {
        ssize_t n = write(fd, s, len);
        if (n > 0) { s += n; len -= (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
}

/* ------------------------------------------------------------------ */
/*  Clipboard (wl_data_device selection)                               */
/* ------------------------------------------------------------------ */

static int clip_is_text_mime(const char *mime)
{
    return !strcmp(mime, "text/plain;charset=utf-8") ||
           !strcmp(mime, "text/plain") ||
           !strcmp(mime, "UTF8_STRING") ||
           !strcmp(mime, "STRING") ||
           !strcmp(mime, "TEXT");
}

static void clip_snapshot_files(App *a, char (*paths)[PATH_MAX], int n, int cut)
{
    memset(&a->clip_snap, 0, sizeof a->clip_snap);
    if (n > 64) n = 64;
    a->clip_snap.n = n > 0 ? n : 0;
    a->clip_snap.cut = cut;
    for (int i = 0; i < a->clip_snap.n; i++)
        snprintf(a->clip_snap.paths[i], PATH_MAX, "%s", paths[i]);
}

static void clip_snapshot_text(App *a, const char *text)
{
    memset(&a->clip_snap, 0, sizeof a->clip_snap);
    snprintf(a->clip_snap.text, sizeof a->clip_snap.text, "%s",
             text ? text : "");
    a->clip_snap.has_text = 1;
    a->n_clip = 0;
    a->clip_cut = 0;
}

/* Queue a nonblocking write for a wl_data_source.send() pipe.  GTK hands
 * these fds to a GOutputStream instead of blocking the Wayland event loop. */
static void clip_write_cancel_all(App *a)
{
    ClipWrite *w = a->clip_writes;
    a->clip_writes = NULL;
    while (w) {
        ClipWrite *next = w->next;
        close(w->fd);
        free(w->buf);
        free(w);
        w = next;
    }
}

static void clip_write_poll(App *a, int fd)
{
    ClipWrite **link = &a->clip_writes;
    while (*link && (*link)->fd != fd) link = &(*link)->next;
    ClipWrite *w = *link;
    if (!w) return;

    while (w->off < w->len) {
        ssize_t n = write(w->fd, w->buf + w->off, w->len - w->off);
        if (n > 0) { w->off += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        break;
    }
    *link = w->next;
    close(w->fd);
    free(w->buf);
    free(w);
}

static void clip_write_enqueue(App *a, int fd, char *buf, size_t len)
{
    if (fd < 0 || !buf) {
        if (fd >= 0) close(fd);
        free(buf);
        return;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    ClipWrite *w = calloc(1, sizeof *w);
    if (!w) { close(fd); free(buf); return; }
    w->fd = fd;
    w->buf = buf;
    w->len = len;
    w->next = a->clip_writes;
    a->clip_writes = w;
    clip_write_poll(a, fd);
}

/* Freeze the current payload for one mime type.  The gnome target carries the
 * cut verb with LF endings; text/uri-list keeps its required CRLF endings. */
static char *clip_build_payload(App *a, const char *mime, size_t *out_len)
{
    ClipSnapshot *s = &a->clip_snap;
    int gnome = !strcmp(mime, "x-special/gnome-copied-files");
    int uris = !strcmp(mime, "text/uri-list");
    size_t cap = 64 * (PATH_MAX * 3 + 32) + 8192;
    char *buf = malloc(cap);
    if (!buf) return NULL;
    size_t len = 0;

#define CLIP_ADD(str_) do {                                     \
        size_t n_ = strlen(str_);                               \
        if (len + n_ + 1 > cap) { free(buf); return NULL; }     \
        memcpy(buf + len, (str_), n_);                          \
        len += n_;                                              \
        buf[len] = 0;                                           \
    } while (0)

    if (s->has_text && !s->n) {
        if (clip_is_text_mime(mime)) {
            CLIP_ADD(s->text);
        } else if (uris || gnome) {
            char uri[PATH_MAX + 32];
            path_to_uri(s->text, uri, sizeof uri);
            if (gnome) CLIP_ADD("copy\n");
            CLIP_ADD(uri);
            if (!gnome) CLIP_ADD("\r\n");
        }
        *out_len = len;
        return buf;
    }

    if (!s->n) { *out_len = 0; return buf; }

    if (gnome) {
        CLIP_ADD(s->cut ? "cut\n" : "copy\n");
        /* Nemo splits this target on '\n' without dropping empty lines, so
         * there must be no trailing newline after the final URI. */
        for (int i = 0; i < s->n; i++) {
            char uri[PATH_MAX + 32];
            path_to_uri(s->paths[i], uri, sizeof uri);
            if (i) CLIP_ADD("\n");
            CLIP_ADD(uri);
        }
    } else {
        for (int i = 0; i < s->n; i++) {
            char line[PATH_MAX * 3 + 32];
            if (clip_is_text_mime(mime)) {
                snprintf(line, sizeof line, "%s\n", s->paths[i]);
            } else {
                char uri[PATH_MAX + 32];
                path_to_uri(s->paths[i], uri, sizeof uri);
                snprintf(line, sizeof line, "%s\r\n", uri);
            }
            CLIP_ADD(line);
        }
    }
#undef CLIP_ADD

    *out_len = len;
    return buf;
}

static void data_source_target_noop(void *data, struct wl_data_source *source,
                                    const char *mime)
{ (void)data; (void)source; (void)mime; }

static void data_source_noop(void *data, struct wl_data_source *source)
{ (void)data; (void)source; }

static void clip_source_send(void *data, struct wl_data_source *source,
                             const char *mime, int fd)
{
    (void)source;
    App *a = data;
    size_t len = 0;
    char *buf = clip_build_payload(a, mime ? mime : "", &len);
    clip_write_enqueue(a, fd, buf, len);
}

static void clip_source_cancelled(void *data, struct wl_data_source *source)
{
    App *a = data;
    if (a->clip_source != source) return;
    clip_write_cancel_all(a);
    wl_data_source_destroy(source);
    a->clip_source = NULL;
    a->n_clip = 0;
    a->clip_cut = 0;
    a->clip_cache_valid = 0;
    memset(&a->clip_snap, 0, sizeof a->clip_snap);
}

static void clip_source_action(void *data, struct wl_data_source *source,
                               uint32_t action)
{ (void)data; (void)source; (void)action; }

static const struct wl_data_source_listener clip_source_listener = {
    .target = data_source_target_noop, .send = clip_source_send,
    .cancelled = clip_source_cancelled,
    .dnd_drop_performed = data_source_noop,
    .dnd_finished = data_source_noop,
    .action = clip_source_action,
};

static void clipboard_publish_snapshot(App *a)
{
    if (!a->data_device || !a->data_device_manager) return;
    uint32_t serial = a->clip_serial ? a->clip_serial : a->pointer_serial;

    clip_read_cancel(a);
    a->clip_cache_valid = 0;
    struct wl_data_source *old = a->clip_source;
    a->clip_source = NULL;

    /* GTK sets the new selection before destroying the old source.  If we
     * destroy first, a clipboard manager can observe an empty selection and
     * restore its own stale payload in the gap. */
    if (!a->clip_snap.n && !a->clip_snap.has_text) {
        clip_write_cancel_all(a);
        wl_data_device_set_selection(a->data_device, NULL, serial);
        if (old) wl_data_source_destroy(old);
        wl_display_flush(a->display);
        return;
    }

    struct wl_data_source *src =
        wl_data_device_manager_create_data_source(a->data_device_manager);
    if (!src) {
        a->clip_source = old;
        return;
    }
    clip_write_cancel_all(a);
    wl_data_source_add_listener(src, &clip_source_listener, a);
    static const char *const mimes[] = {
        "x-special/gnome-copied-files",
        "text/uri-list",
        "text/plain;charset=utf-8",
        "text/plain",
        "UTF8_STRING",
        "STRING",
        "TEXT",
    };
    for (unsigned i = 0; i < sizeof mimes / sizeof mimes[0]; i++)
        wl_data_source_offer(src, mimes[i]);
    a->clip_source = src;
    wl_data_device_set_selection(a->data_device, src, serial);
    if (old) wl_data_source_destroy(old);
    wl_display_flush(a->display);
}

/* Cut/Copy freezes the selected paths here.  Later selection changes cannot
 * make a pending paste send the wrong payload. */
static void clipboard_publish(App *a)
{
    clip_snapshot_files(a, a->clipboard, a->n_clip, a->clip_cut);
    clipboard_publish_snapshot(a);
}

static void clipboard_publish_text(App *a, const char *text)
{
    clip_snapshot_text(a, text);
    clipboard_publish_snapshot(a);
}

static int clipboard_has(App *a)
{
    return a->n_clip > 0 || a->clip_source || a->clip_snap.has_text ||
           (a->clip_ctx && (a->clip_ctx->uris || a->clip_ctx->gnome ||
                            a->clip_ctx->text));
}

static void clip_read_cancel(App *a)
{
    if (a->clip_read.fd >= 0) {
        close(a->clip_read.fd);
        a->clip_read.fd = -1;
    }
    a->clip_read.len = 0;
    a->clip_read.overflow = 0;
}

static int clipboard_store_payload(App *a, const char *buf, int gnome,
                                   int *cut)
{
    *cut = 0;
    if (!buf || !*buf) return 0;

    const char *lines = buf;
    if (gnome) {
        const char *nl = strchr(buf, '\n');
        if (!nl) return 0;
        size_t vlen = (size_t)(nl - buf);
        if (vlen == 3 && !strncmp(buf, "cut", 3)) *cut = 1;
        lines = nl + 1;
    }

    int count = 0;
    char *save = NULL;
    char *copy = strdup(lines);
    if (!copy) return 0;
    for (char *line = strtok_r(copy, "\r\n", &save);
         line && count < 64; line = strtok_r(NULL, "\r\n", &save)) {
        if (!*line || *line == '#') continue;
        char path[PATH_MAX];
        if (!strncmp(line, "file://", 7))
            uri_to_path(line, path, sizeof path);
        else
            snprintf(path, sizeof path, "%s", line);
        if (!*path || access(path, F_OK) != 0) continue;
        snprintf(a->clipboard[count], PATH_MAX, "%s", path);
        count++;
    }
    free(copy);
    return count;
}

/* Nonblocking replacement for the old blocking clipboard_read_offer(). */
static int clipboard_start_async(App *a)
{
    DataOffer *ctx = a->clip_ctx;
    if (!ctx || !(ctx->uris || ctx->gnome || ctx->text)) return 0;

    a->clip_cache_valid = 0;
    const char *mime;
    if (ctx->gnome) mime = "x-special/gnome-copied-files";
    else if (ctx->uris) mime = "text/uri-list";
    else if (ctx->text_mime[0]) mime = ctx->text_mime;
    else mime = "text/plain;charset=utf-8";

    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) return 0;
    wl_data_offer_receive(ctx->offer, mime, p[1]);
    close(p[1]);
    int flags = fcntl(p[0], F_GETFL, 0);
    if (flags >= 0) fcntl(p[0], F_SETFL, flags | O_NONBLOCK);
    wl_display_flush(a->display);

    clip_read_cancel(a);
    ClipRead *r = &a->clip_read;
    r->fd = p[0];
    r->len = 0;
    r->overflow = 0;
    r->attempt++;
    r->gnome = ctx->gnome ? 1 : 0;
    r->deadline = mono_sec() + 5.0;
    return 1;
}

/* Called from the main poll loop whenever the transfer fd is readable or
 * its deadline has passed.  The compositor keeps the UI loop alive while
 * the source process writes, so we never block inside a key handler. */
static void clip_read_drain(App *a)
{
    ClipRead *r = &a->clip_read;
    if (r->fd < 0) return;

    for (;;) {
        if (r->len + 1 >= sizeof r->buf) {
            r->overflow = 1;
            break;
        }
        ssize_t n = read(r->fd, r->buf + r->len,
                         sizeof r->buf - 1 - r->len);
        if (n > 0) { r->len += (size_t)n; continue; }
        if (n == 0) break;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (mono_sec() >= r->deadline) {
                status_set(a, "Clipboard source timed out");
                clip_read_cancel(a);
            }
            return;
        }
        break;
    }

    r->buf[r->len] = 0;
    int gnome = r->gnome;
    int empty = (r->len == 0);
    int overflow = r->overflow;
    close(r->fd);
    r->fd = -1;
    r->len = 0;

    if (overflow) {
        status_set(a, "Clipboard payload is too large");
        return;
    }

    /* Guard against a focus change replacing the offer just before receive().
     * An inert offer closes the pipe immediately, so retry once against the
     * live offer if the compositor published one. */
    if (empty && r->attempt < 3) {
        DataOffer *old = a->clip_ctx;
        if (wl_display_roundtrip(a->display) == 0 &&
            a->clip_ctx && a->clip_ctx != old &&
            (a->clip_ctx->uris || a->clip_ctx->gnome || a->clip_ctx->text) &&
            clipboard_start_async(a))
            return;
    }

    int cut = 0;
    int count = clipboard_store_payload(a, r->buf, gnome, &cut);
    if (!count) {
        status_set(a, "Clipboard has no file paths");
        return;
    }
    a->n_clip = count;
    a->clip_cut = cut;
    a->clip_cache_valid = 1;   /* GTK-style per-offer buffer cache */
    do_paste(a, r->has_dest ? r->dest : NULL);
}

/* Pull a remote selection into a pending async read, or use local state.
 * A zero return with an active offer means paste will finish later. */
static int clipboard_fetch(App *a, int *cut, const char *dest_dir)
{
    *cut = 0;
    /* If we own the selection, our staged payload wins even before the
     * compositor echoes the selection event back to us. */
    if (a->clip_source) {
        if (a->n_clip > 0) {
            *cut = a->clip_cut;
            return a->n_clip;
        }
        if (a->clip_snap.has_text && !a->clip_snap.n) {
            int c = 0;
            int n = clipboard_store_payload(a, a->clip_snap.text, 0, &c);
            if (n) return n;
        }
    }
    /* A completed read is cached until the selection changes, just as GTK
     * caches each SelectionBuffer on the wl_data_offer. */
    if (a->clip_ctx && a->clip_cache_valid && a->n_clip > 0) {
        *cut = a->clip_cut;
        return a->n_clip;
    }
    if (a->clip_ctx && (a->clip_ctx->uris || a->clip_ctx->gnome ||
                        a->clip_ctx->text)) {
        a->clip_read.attempt = 0;   /* new paste, not an empty-offer retry */
        if (clipboard_start_async(a)) {
            ClipRead *r = &a->clip_read;
            r->has_dest = dest_dir && *dest_dir;
            if (r->has_dest)
                snprintf(r->dest, sizeof r->dest, "%s", dest_dir);
            else
                r->dest[0] = '\0';
            return 0;
        }
    }
    if (a->n_clip > 0) {
        *cut = a->clip_cut;
        return a->n_clip;
    }
    if (a->clip_snap.has_text && !a->clip_snap.n) {
        int c = 0;
        int n = clipboard_store_payload(a, a->clip_snap.text, 0, &c);
        if (n) return n;
    }
    return 0;
}

static void dnd_icon_destroy(App *a);

static void dnd_source_send(void *data, struct wl_data_source *source,
                            const char *mime, int fd)
{
    (void)source;
    App *a = data;
    int gnome = !strcmp(mime, "x-special/gnome-copied-files");
    const char *eol = gnome ? "\n" : "\r\n";
    const char *prefix = "";
    if (gnome)
        prefix = a->dnd_action == WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE
                     ? "cut\n" : "copy\n";
    else if (strcmp(mime, "text/uri-list") && strcmp(mime, "text/plain") &&
             strcmp(mime, "text/plain;charset=utf-8") &&
             strcmp(mime, "UTF8_STRING") && strcmp(mime, "STRING")) {
        close(fd);
        return;
    }

    char buf[16384];
    size_t len = 0;
    size_t plen = strlen(prefix);
    if (plen < sizeof buf) { memcpy(buf, prefix, plen); len = plen; }
    int nsrc = a->n_dnd_paths ? a->n_dnd_paths : a->n_ents;
    for (int i = 0; i < nsrc && len + 300 < sizeof buf; i++) {
        if (!a->n_dnd_paths && !a->selected[i]) continue;
        const char *path = a->n_dnd_paths ? a->dnd_paths[i] : a->ents[i].path;
        char uri[PATH_MAX + 32];
        path_to_uri(path, uri, sizeof uri);
        int n = snprintf(buf + len, sizeof buf - len, "%s%s", uri, eol);
        if (n <= 0 || (size_t)n >= sizeof buf - len) break;
        len += (size_t)n;
    }
    dnd_write_all(fd, buf, len);
    close(fd);
}

static void dnd_source_reset(App *a, struct wl_data_source *source)
{
    if (a->dnd_source == source) {
        wl_data_source_destroy(source);
        a->dnd_source = NULL;
        a->dnd_actions_set = 0;
    }
    dnd_icon_destroy(a);
    a->dnd_pending = 0;
    /* Do not let a finished drag's payload influence a later external offer. */
    a->n_dnd_paths = 0;
}

static void dnd_source_done(void *data, struct wl_data_source *source)
{
    dnd_source_reset(data, source);
}

static void dnd_source_action(void *data, struct wl_data_source *source,
                              uint32_t action)
{
    (void)source;
    App *a = data;
    a->dnd_action = action;
}

static const struct wl_data_source_listener dnd_source_listener = {
    .target = data_source_target_noop, .send = dnd_source_send,
    .cancelled = dnd_source_done,
    .dnd_drop_performed = data_source_noop,
    .dnd_finished = dnd_source_done, .action = dnd_source_action,
};

/* Build a small surface showing the dragged item's icon.  The compositor
 * places it under the pointer for the duration of the drag. */
static struct wl_surface *dnd_icon_create(App *a)
{
    int sel = -1;
    for (int i = 0; i < a->n_ents; i++)
        if (a->selected[i]) { sel = i; break; }
    if (sel < 0) return NULL;

    /* Render the drag icon exactly like the item appears in the current
     * view: the large plate icons in icon/tiles, the small glyph in list/
     * details, at the same logical size and output DPI. */
    int big = a->view == VIEW_ICONS || a->view == VIEW_TILES;
    double icon_sz = a->view == VIEW_TILES ? 64.0
                     : (big ? 48.0 : 19.0);
    const double pad = 4.0;
    int scale = a->scale > 0 ? a->scale : 1;
    int SZ = (int)ceil((icon_sz + 2.0 * pad) * (double)scale);
    if (SZ < 8) SZ = 8;

    ShmBuf *b = next_buffer(a, &a->dnd_icon_buf, 1, SZ, SZ);
    if (!b) return NULL;

    cairo_surface_t *cs = cairo_image_surface_create_for_data(
        b->data, CAIRO_FORMAT_ARGB32, SZ, SZ, SZ * 4);
    if (cairo_surface_status(cs) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(cs);
        return NULL;
    }
    cairo_t *cr = cairo_create(cs);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_scale(cr, scale, scale);
    icon_draw_entry(a, cr, &a->ents[sel], icon_sz, pad, pad, big);
    cairo_destroy(cr);
    cairo_surface_flush(cs);
    cairo_surface_destroy(cs);

    if (!a->dnd_icon_surface)
        a->dnd_icon_surface = wl_compositor_create_surface(a->compositor);
    if (!a->dnd_icon_surface) return NULL;
    wl_surface_attach(a->dnd_icon_surface, b->buffer, 0, 0);
    wl_surface_damage(a->dnd_icon_surface, 0, 0, SZ, SZ);
    if (wl_surface_get_version(a->dnd_icon_surface) >= 3)
        wl_surface_set_buffer_scale(a->dnd_icon_surface, scale);
    wl_surface_commit(a->dnd_icon_surface);
    b->busy = 1;
    return a->dnd_icon_surface;
}

static void dnd_icon_destroy(App *a)
{
    if (a->dnd_icon_surface) {
        wl_surface_destroy(a->dnd_icon_surface);
        a->dnd_icon_surface = NULL;
    }
    if (a->dnd_icon_buf.buffer) {
        shm_buffer_destroy(&a->dnd_icon_buf);
        memset(&a->dnd_icon_buf, 0, sizeof a->dnd_icon_buf);
    }
}

static void dnd_begin(App *a)
{
    if (!a->dnd_pending || a->dnd_source || !a->data_device_manager ||
        !a->data_device) return;
    int nsel = 0;
    for (int i = 0; i < a->n_ents; i++) if (a->selected[i]) nsel++;
    if (!nsel) { a->dnd_pending = 0; return; }

    /* Freeze the payload now: the user can change the selection while the
     * compositor owns the pointer, and receiving our own offer later must not
     * depend on the source running a nested Wayland dispatch. */
    a->n_dnd_paths = 0;
    for (int i = 0; i < a->n_ents && a->n_dnd_paths < 64; i++)
        if (a->selected[i])
            snprintf(a->dnd_paths[a->n_dnd_paths++], PATH_MAX, "%s",
                     a->ents[i].path);

    struct wl_data_source *src =
        wl_data_device_manager_create_data_source(a->data_device_manager);
    if (!src) return;
    wl_data_source_add_listener(src, &dnd_source_listener, a);
    wl_data_source_offer(src, "text/uri-list");
    wl_data_source_offer(src, "x-special/gnome-copied-files");
    wl_data_source_offer(src, "text/plain;charset=utf-8");
    a->dnd_source = src;
    a->dnd_actions_set = 0;
    a->dnd_pending = 0;
    a->dnd_action = 0;
    a->dnd_drop_kind = DND_DROP_NONE;
    a->dnd_drop_dir[0] = 0;
    dnd_modifiers_snapshot(a);
    dnd_source_update_actions(a);
    a->drag_select = 0;
    struct wl_surface *icon = dnd_icon_create(a);
    wl_data_device_start_drag(a->data_device, src, a->surface, icon,
                              a->dnd_press_serial);
    wl_display_flush(a->display);
}

static int dnd_receive_uris(App *a, struct wl_data_offer *offer,
                            const char *dest_dir, int *did_move)
{
    if (did_move) *did_move = 0;
    const char *mime = a->dnd_have_gnome ? "x-special/gnome-copied-files"
                                         : "text/uri-list";
    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) return 0;
    wl_data_offer_receive(offer, mime, p[1]);
    close(p[1]);
    wl_display_flush(a->display);

    char buf[16384];
    size_t len = 0;
    struct pollfd pf = { .fd = p[0], .events = POLLIN };
    while (len < sizeof buf - 1) {
        if (poll(&pf, 1, 2000) <= 0) break;
        ssize_t n = read(p[0], buf + len, sizeof buf - 1 - len);
        if (n <= 0) break;
        len += (size_t)n;
    }
    close(p[0]);
    buf[len] = 0;

    /* Skip the gnome cut/copy verb.  The action is chosen from the Windows
     * rules and the paths we just received, not from the source's verb: it may
     * be advertising the action its compositor negotiated rather than what
     * Explorer would do for this destination. */
    char *lines = buf;
    if (a->dnd_have_gnome) {
        char *nl = strchr(buf, '\n');
        if (nl) lines = nl + 1;
    }

    char paths[64][PATH_MAX];
    int count = 0;
    char *save = NULL;
    for (char *line = strtok_r(lines, "\r\n", &save);
         line && count < 64; line = strtok_r(NULL, "\r\n", &save)) {
        if (!*line || *line == '#') continue;
        char path[PATH_MAX];
        uri_to_path(line, path, sizeof path);
        if (!*path || access(path, F_OK) != 0) continue;
        snprintf(paths[count++], PATH_MAX, "%s", path);
    }
    if (!count) return 0;

    const char *dst = dest_dir && *dest_dir ? dest_dir : a->cwd;
    int cut = dnd_decide_action(a, paths[0], dst) ==
              WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
    if (dest_dir && *dest_dir) sort_freeze_dir(a, dest_dir);

    for (int i = 0; i < count; i++)
        snprintf(a->clipboard[i], PATH_MAX, "%s", paths[i]);
    a->n_clip = count;
    a->clip_cut = cut;
    do_paste(a, dest_dir);
    if (did_move) *did_move = cut;
    return 1;
}

/* MIME events arrive before enter()/selection(), so record them on the
 * offer context rather than in a shared "new offer" slot. */
static void dnd_offer_offer(void *data, struct wl_data_offer *offer,
                            const char *mime)
{
    (void)offer;
    DataOffer *ctx = data;
    if (!strcmp(mime, "text/uri-list")) ctx->uris = 1;
    if (!strcmp(mime, "x-special/gnome-copied-files")) ctx->gnome = 1;
    if (clip_is_text_mime(mime)) {
        ctx->text = 1;
        if (!ctx->text_mime[0])
            snprintf(ctx->text_mime, sizeof ctx->text_mime, "%s", mime);
    }
}

static void dnd_offer_source_actions(void *data, struct wl_data_offer *offer,
                                     uint32_t actions)
{ (void)data; (void)offer; (void)actions; }

static void dnd_offer_action(void *data, struct wl_data_offer *offer,
                             uint32_t action)
{
    (void)offer;
    DataOffer *ctx = data;
    if (ctx->app->dnd_ctx == ctx)
        ctx->app->dnd_offer_action = action;
}

static const struct wl_data_offer_listener dnd_offer_listener = {
    .offer = dnd_offer_offer, .source_actions = dnd_offer_source_actions,
    .action = dnd_offer_action,
};

static DataOffer *data_offer_create(App *a, struct wl_data_offer *offer)
{
    DataOffer *ctx = calloc(1, sizeof *ctx);
    if (!ctx) { wl_data_offer_destroy(offer); return NULL; }
    ctx->app = a;
    ctx->offer = offer;
    ctx->next = a->offers;
    a->offers = ctx;
    wl_data_offer_add_listener(offer, &dnd_offer_listener, ctx);
    return ctx;
}

static DataOffer *data_offer_find(App *a, struct wl_data_offer *offer)
{
    for (DataOffer *c = a->offers; c; c = c->next)
        if (c->offer == offer) return c;
    return NULL;
}

static void data_offer_destroy(App *a, DataOffer *ctx)
{
    if (!ctx) return;
    DataOffer **link = &a->offers;
    while (*link && *link != ctx) link = &(*link)->next;
    if (*link) *link = ctx->next;
    if (a->clip_ctx == ctx) {
        a->clip_ctx = NULL;
        a->clip_offer = NULL;
        a->clip_cache_valid = 0;
        clip_read_cancel(a);
    }
    if (a->dnd_ctx == ctx) {
        a->dnd_ctx = NULL;
        a->dnd_offer = NULL;
    }
    wl_data_offer_destroy(ctx->offer);
    free(ctx);
}

/* Offers that never became active (focus changes, cancelled drags) would
 * otherwise live until exit.  Keep the active contexts and the new one. */
static void data_offer_prune(App *a, DataOffer *keep)
{
    DataOffer *c = a->offers;
    while (c) {
        DataOffer *next = c->next;
        if (c != keep && c != a->clip_ctx && c != a->dnd_ctx)
            data_offer_destroy(a, c);
        c = next;
    }
}

static void data_offer_destroy_all(App *a)
{
    clip_read_cancel(a);
    a->clip_cache_valid = 0;
    while (a->offers) data_offer_destroy(a, a->offers);
    a->clip_ctx = a->dnd_ctx = NULL;
    a->clip_offer = a->dnd_offer = NULL;
}

/* What is under the drop point.  Background drops use the current folder,
 * folder drops land in that folder, and file drops are ignored. */
static int dnd_drop_target(App *a, double x, double y, char dir[PATH_MAX])
{
    if (x < SIDEBAR_W || y < file_top_y(a) || y >= a->WIN_H - STATUS_H)
        return DND_DROP_NONE;
    int idx = -1;
    if (a->view == VIEW_ICONS || a->view == VIEW_TILES) {
        if (!icon_grid_hit(a, x, y, &idx)) return DND_DROP_NONE;
    } else {
        idx = (int)((y - file_top_y(a)) / list_row_h(a)) + scroll_hit(a);
    }
    if (idx < 0 || idx >= a->n_ents) return DND_DROP_NONE;
    Entry *e = &a->ents[idx];
    if (!e->is_dir) return DND_DROP_FILE;
    /* Our own drag dropped on itself is a no-op, not a move into cwd. */
    if (a->dnd_source) {
        for (int i = 0; i < a->n_dnd_paths; i++)
            if (!strcmp(e->path, a->dnd_paths[i])) return DND_DROP_NOOP;
    }
    if (dir) snprintf(dir, PATH_MAX, "%s", e->path);
    return DND_DROP_DIR;
}

/* Our own drag coming back to us: copy/move the snapshotted files without
 * going through wl_data_offer.receive().  A client cannot dispatch the
 * compositor's wl_data_source.send event while blocked on the transfer pipe.
 * Dropping onto a file or a dragged item itself does nothing. */
static void dnd_internal_drop(App *a, int target, const char *dir)
{
    if (target == DND_DROP_FILE || target == DND_DROP_NOOP ||
        !a->dnd_source || !a->n_dnd_paths) {
        a->dnd_target_surface = NULL;
        return;
    }

    char saved_clip[64][PATH_MAX];
    int saved_n = a->n_clip, saved_cut = a->clip_cut;
    for (int i = 0; i < saved_n; i++)
        memcpy(saved_clip[i], a->clipboard[i], PATH_MAX);

    for (int i = 0; i < a->n_dnd_paths; i++)
        snprintf(a->clipboard[i], PATH_MAX, "%s", a->dnd_paths[i]);
    a->n_clip = a->n_dnd_paths;
    const char *dst = dir && *dir ? dir : a->cwd;
    uint32_t action = dnd_decide_action(a, a->dnd_paths[0], dst);
    a->dnd_action = action;
    a->clip_cut = action == WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
    if (dir && *dir) sort_freeze_dir(a, dir);
    do_paste(a, dir);
    /* The transfer is asynchronous; keep xfer_finish() from clearing the
     * clipboard we just restored for the user. */
    if (a->xfer.active) a->xfer.internal = 1;

    for (int i = 0; i < saved_n; i++)
        memcpy(a->clipboard[i], saved_clip[i], PATH_MAX);
    a->n_clip = saved_n;
    a->clip_cut = saved_cut;
    a->dnd_target_surface = NULL;
}

/* v3 offers must be finished, otherwise wlroots turns a successful drop into
 * wl_data_source.cancelled on the source side instead of dnd_finished. */
static void dnd_offer_release(App *a, int success)
{
    DataOffer *ctx = a->dnd_ctx;
    if (ctx) {
        struct wl_data_offer *offer = ctx->offer;
        if (success && a->dnd_accepted &&
            wl_data_offer_get_version(offer) >= WL_DATA_OFFER_FINISH_SINCE_VERSION &&
            a->dnd_offer_action != WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE &&
            a->dnd_offer_action != WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK)
            wl_data_offer_finish(offer);
        data_offer_destroy(a, ctx);
    }
    a->dnd_accept = a->dnd_accepted = 0;
    a->dnd_offer_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    a->dnd_target_surface = NULL;
    a->dnd_drop_kind = DND_DROP_NONE;
    a->dnd_drop_dir[0] = 0;
    dnd_folder_anim_stop(a);
    data_offer_prune(a, NULL);
}

static void dnd_data_device_enter(void *data, struct wl_data_device *device,
                                  uint32_t serial, struct wl_surface *surface,
                                  wl_fixed_t x, wl_fixed_t y,
                                  struct wl_data_offer *offer)
{
    (void)device;
    App *a = data;
    if (a->dnd_ctx) data_offer_destroy(a, a->dnd_ctx);
    DataOffer *ctx = data_offer_find(a, offer);
    if (!ctx) ctx = data_offer_create(a, offer);
    a->dnd_ctx = ctx;
    a->dnd_offer = ctx ? offer : NULL;
    a->dnd_enter_serial = serial;
    a->dnd_offer_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    a->dnd_target_surface = (surface == a->surface) ? surface : NULL;
    a->dnd_drop_x = wl_fixed_to_double(x);
    a->dnd_drop_y = wl_fixed_to_double(y);
    if (!ctx) return;
    /* Mime events were delivered before enter(); use what we recorded. */
    a->dnd_accept = ctx->uris || ctx->gnome;
    a->dnd_have_gnome = ctx->gnome;
    a->dnd_accepted = 0;
    if (a->dnd_accept) {
        wl_data_offer_accept(offer, serial, a->dnd_have_gnome
                             ? "x-special/gnome-copied-files" : "text/uri-list");
        a->dnd_accepted = 1;
    }
    dnd_target_refresh(a);
    data_offer_prune(a, ctx);
}

static void dnd_data_device_motion(void *data, struct wl_data_device *device,
                                   uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)device; (void)time;
    App *a = data;
    a->dnd_drop_x = wl_fixed_to_double(x);
    a->dnd_drop_y = wl_fixed_to_double(y);
    dnd_target_refresh(a);
}

static void dnd_data_device_leave(void *data, struct wl_data_device *device)
{
    (void)device;
    App *a = data;
    if (a->dnd_ctx) data_offer_destroy(a, a->dnd_ctx);
    a->dnd_accept = a->dnd_accepted = 0;
    a->dnd_offer_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    a->dnd_target_surface = NULL;
    a->dnd_drop_kind = DND_DROP_NONE;
    a->dnd_drop_dir[0] = 0;
    dnd_folder_anim_stop(a);
    data_offer_prune(a, NULL);
}

static void dnd_data_device_drop(void *data, struct wl_data_device *device)
{
    (void)device;
    App *a = data;
    char folder[PATH_MAX] = { 0 };
    int target = (a->dnd_target_surface == a->surface)
                     ? dnd_drop_target(a, a->dnd_drop_x, a->dnd_drop_y, folder)
                     : DND_DROP_NONE;
    /* Dropping on a file is deliberately inert.  Do not finish the offer: a
     * source offering MOVE would otherwise delete its originals on finish. */
    if (target == DND_DROP_FILE || target == DND_DROP_NOOP) {
        a->dnd_target_surface = NULL;
        dnd_offer_release(a, 0);
        return;
    }
    const char *dir = target == DND_DROP_DIR ? folder : NULL;

    int ok = 0, did_move = 0;
    if (a->dnd_source) {
        dnd_internal_drop(a, target, dir);
        ok = 1;                 /* no pipe transfer: no deadlock, no data lost */
    } else if (a->dnd_offer && a->dnd_accept) {
        ok = dnd_receive_uris(a, a->dnd_offer, dir, &did_move);
    }
    /* We may have performed a copy while the compositor negotiated MOVE.
     * Finishing then would make the source delete its originals too, so leave
     * the offer unfinished and let the source treat it as cancelled. */
    if (ok && !did_move &&
        a->dnd_offer_action == WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE)
        ok = 0;
    dnd_offer_release(a, ok);
}

static void dnd_data_device_selection(void *data, struct wl_data_device *device,
                                      struct wl_data_offer *offer)
{
    (void)device;
    App *a = data;
    clip_read_cancel(a);
    a->clip_cache_valid = 0;
    if (a->clip_ctx) data_offer_destroy(a, a->clip_ctx);

    /* The compositor echoes our own selection back to us.  Keep the staged
     * clipboard payload: clearing it here would make the next local paste
     * fail after copy/cut. */
    if (a->clip_source) {
        if (offer) {
            DataOffer *ctx = data_offer_find(a, offer);
            if (ctx) data_offer_destroy(a, ctx);
            else data_offer_create(a, offer);
        }
        data_offer_prune(a, NULL);
        return;
    }

    a->n_clip = 0;
    a->clip_cut = 0;
    if (offer) {
        DataOffer *ctx = data_offer_find(a, offer);
        if (!ctx) ctx = data_offer_create(a, offer);
        if (ctx && (ctx->uris || ctx->gnome || ctx->text)) {
            a->clip_ctx = ctx;
            a->clip_offer = offer;
        } else if (ctx) {
            data_offer_destroy(a, ctx);
        }
    }
    data_offer_prune(a, NULL);
}

static void dnd_data_device_data_offer(void *data,
                                       struct wl_data_device *device,
                                       struct wl_data_offer *offer)
{
    (void)device;
    App *a = data;
    /* Create a context now; MIME events that follow are recorded on it. */
    data_offer_create(a, offer);
}

static const struct wl_data_device_listener dnd_data_device_listener = {
    .data_offer = dnd_data_device_data_offer,
    .enter = dnd_data_device_enter, .leave = dnd_data_device_leave,
    .motion = dnd_data_device_motion, .drop = dnd_data_device_drop,
    .selection = dnd_data_device_selection,
};

static void release_seat(App *a)
{
    clip_write_cancel_all(a);
    if (a->clip_source) {
        wl_data_source_destroy(a->clip_source);
        a->clip_source = NULL;
    }
    data_offer_destroy_all(a);
    if (a->data_device) {
        wl_data_device_destroy(a->data_device);
        a->data_device = NULL;
    }
    if (a->dnd_source) {
        wl_data_source_destroy(a->dnd_source);
        a->dnd_source = NULL;
    }
    a->dnd_actions_set = 0;
    a->dnd_pending = 0;
    a->n_dnd_paths = 0;
    a->dnd_target_surface = NULL;
    a->dnd_offer_action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    dnd_folder_anim_clear(a);
    if (a->cursor_device) {
        wp_cursor_shape_device_v1_destroy(a->cursor_device);
        a->cursor_device = NULL;
    }
    if (a->pointer) { wl_pointer_destroy(a->pointer); a->pointer = NULL; }
    if (a->keyboard) { wl_keyboard_destroy(a->keyboard); a->keyboard = NULL; }
    if (a->seat) { wl_seat_destroy(a->seat); a->seat = NULL; }
    a->seat_global = 0;
}

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    App *a = data;
    if (a->data_device_manager && !a->data_device) {
        a->data_device = wl_data_device_manager_get_data_device(
            a->data_device_manager, seat);
        if (a->data_device)
            wl_data_device_add_listener(a->data_device,
                                        &dnd_data_device_listener, a);
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !a->pointer) {
        a->pointer = wl_seat_get_pointer(seat);
        if (a->pointer) wl_pointer_add_listener(a->pointer, &pointer_listener, a);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && a->pointer) {
        if (a->cursor_device) {
            wp_cursor_shape_device_v1_destroy(a->cursor_device);
            a->cursor_device = NULL;
        }
        wl_pointer_destroy(a->pointer);
        a->pointer = NULL;
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !a->keyboard) {
        a->keyboard = wl_seat_get_keyboard(seat);
        if (a->keyboard) wl_keyboard_add_listener(a->keyboard, &keyboard_listener, a);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && a->keyboard) {
        wl_keyboard_destroy(a->keyboard);
        a->keyboard = NULL;
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities, .name = seat_name,
};

static void registry_global(void *data, struct wl_registry *reg,
                            uint32_t name, const char *iface, uint32_t ver)
{
    App *a = data;
    if (!strcmp(iface, wl_compositor_interface.name)) {
        if (!a->compositor)
            a->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                             ver < 4 ? ver : 4);
    } else if (!strcmp(iface, wl_shm_interface.name)) {
        if (!a->shm) {
            a->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
            if (a->shm) wl_shm_add_listener(a->shm, &shm_listener, a);
        }
    } else if (!strcmp(iface, wl_data_device_manager_interface.name)) {
        if (!a->data_device_manager)
            a->data_device_manager = wl_registry_bind(reg, name,
                &wl_data_device_manager_interface, ver < 3 ? ver : 3);
    } else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        if (!a->wm_base) {
            a->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
            if (a->wm_base) xdg_wm_base_add_listener(a->wm_base, &wm_listener, a);
        }
    } else if (!strcmp(iface, zxdg_decoration_manager_v1_interface.name)) {
        a->deco_manager = wl_registry_bind(reg, name,
            &zxdg_decoration_manager_v1_interface, 1);
    } else if (!strcmp(iface, xdg_toplevel_icon_manager_v1_interface.name)) {
        a->icon_manager = wl_registry_bind(reg, name,
            &xdg_toplevel_icon_manager_v1_interface, 1);
    } else if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name)) {
        a->cursor_manager = wl_registry_bind(reg, name,
            &wp_cursor_shape_manager_v1_interface, 1);
    } else if (!strcmp(iface, wl_seat_interface.name)) {
        if (a->seat) return;
        a->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                   ver < 5 ? ver : 5);
        if (a->seat) {
            a->seat_global = name;
            wl_seat_add_listener(a->seat, &seat_listener, a);
        }
    } else if (!strcmp(iface, wl_output_interface.name)) {
        for (int i = 0; i < MAX_OUTPUTS; i++) {
            Output *o = &a->outputs[i];
            if (o->output) continue;
            o->output = wl_registry_bind(reg, name, &wl_output_interface,
                                         ver < 2 ? ver : 2);
            if (!o->output) return;
            o->global_name = name;
            o->scale = 1;
            o->entered = 0;
            o->app = a;
            wl_output_add_listener(o->output, &output_listener, o);
            break;
        }
    }
}

static void registry_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)reg;
    App *a = data;
    if (a->seat && name == a->seat_global) release_seat(a);
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        Output *o = &a->outputs[i];
        if (!o->output || o->global_name != name) continue;
        wl_output_destroy(o->output);
        o->output = NULL;
        o->entered = 0;
        recalc_scale(a);
    }
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global, .global_remove = registry_remove,
};

static int wayland_start(App *a)
{
    a->display = wl_display_connect(NULL);
    if (!a->display) {
        fprintf(stderr, "jtfiles: cannot connect to a Wayland display\n");
        return 0;
    }
    a->registry = wl_display_get_registry(a->display);
    wl_registry_add_listener(a->registry, &registry_listener, a);
    if (wl_display_roundtrip(a->display) < 0 ||
        wl_display_roundtrip(a->display) < 0) {
        fprintf(stderr, "jtfiles: Wayland roundtrip failed\n");
        return 0;
    }
    if (!a->compositor || !a->shm || !a->wm_base) {
        fprintf(stderr, "jtfiles: missing wl_compositor, wl_shm or xdg_wm_base\n");
        return 0;
    }
    if (!a->has_argb) {
        fprintf(stderr, "jtfiles: compositor has no ARGB8888 shm format\n");
        return 0;
    }
    a->surface = wl_compositor_create_surface(a->compositor);
    if (!a->surface) return 0;
    wl_surface_add_listener(a->surface, &surface_listener, a);
    if (wl_surface_get_version(a->surface) < 3) {
        a->scale = 1;
        a->fixed_scale = 1;
    }
    a->xdg_surface = xdg_wm_base_get_xdg_surface(a->wm_base, a->surface);
    if (!a->xdg_surface) return 0;
    xdg_surface_add_listener(a->xdg_surface, &xdg_surface_listener, a);
    a->toplevel = xdg_surface_get_toplevel(a->xdg_surface);
    if (!a->toplevel) return 0;

    /* Restore the saved size before advertising window geometry. Otherwise
       the first geometry is the design fallback while the first buffer uses
       the restored size, so compositor-side decorations are laid out for the
       wrong width and never cover the whole window. */
    if (a->state_w > 0 && a->state_h > 0) {
        if (a->state_w < (int)MIN_W) a->state_w = (int)MIN_W;
        if (a->state_h < (int)MIN_H) a->state_h = (int)MIN_H;
        a->WIN_W = a->state_w;
        a->WIN_H = a->state_h;
    }
    xdg_surface_set_window_geometry(a->xdg_surface, 0, 0,
                                    (int)a->WIN_W, (int)a->WIN_H);
    xdg_toplevel_add_listener(a->toplevel, &toplevel_listener, a);
    xdg_toplevel_set_title(a->toplevel, "JT Files");
    xdg_toplevel_set_app_id(a->toplevel, "jtfiles");
    xdg_toplevel_set_min_size(a->toplevel, (int)MIN_W, (int)MIN_H);

    if (a->state_maximized) xdg_toplevel_set_maximized(a->toplevel);

    if (a->deco_manager) {
        a->decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(
            a->deco_manager, a->toplevel);
        if (a->decoration) {
            zxdg_toplevel_decoration_v1_add_listener(a->decoration,
                                                     &deco_listener, a);
            zxdg_toplevel_decoration_v1_set_mode(a->decoration,
                ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        }
    }
    if (a->icon_manager) {
        struct xdg_toplevel_icon_v1 *icon =
            xdg_toplevel_icon_manager_v1_create_icon(a->icon_manager);
        if (icon) {
            xdg_toplevel_icon_v1_set_name(icon, "jtfiles");
            xdg_toplevel_icon_manager_v1_set_icon(a->icon_manager,
                                                  a->toplevel, icon);
            xdg_toplevel_icon_v1_destroy(icon);
        }
    }
    /* An initial commit is needed for the compositor to create/map the view
       and send the first configure. Geometry is already set above with the
       restored size, so this commit carries the correct SSD frame extents. */
    if (wl_surface_get_version(a->surface) >= 3)
        wl_surface_set_buffer_scale(a->surface, a->scale);
    wl_surface_commit(a->surface);
    return 1;
}

static int menu_stop_lap_node(Menu *m, void *ctx)
{
    (void)ctx;
    m->popup_anim_active = 0;
    m->popup_anim_start = 0.0;
    m->dirty = 1;
    return 0;
}

/* Stop any in-flight laps when the shared toggle is switched off. */
static void appearance_menu_stop_lap(Menu *m)
{
    menu_tree_walk(m, menu_stop_lap_node, NULL);
}

static int appearance_config_bool(const char *value)
{
    if (!strcasecmp(value, "true")) return 1;
    if (!strcasecmp(value, "false")) return 0;
    return 0; /* off unless explicitly enabled, as in jtlabwc */
}

/* Read ~/.config/jt/appearance.conf with the same keys and default as
 * jtlabwc: a bare true/false, or accent_border_animation / the legacy
 * jtlabwc_border_anim_enabled key.  Off when unset. */
static void appearance_config_load(App *a)
{
    char old_theme[sizeof a->icon_theme];
    snprintf(old_theme, sizeof old_theme, "%s", a->icon_theme);

    a->border_anim_enabled = 0;
    snprintf(a->icon_theme, sizeof a->icon_theme, "hicolor");

    const char *home = getenv("HOME");
    if (home && *home) {
        char path[512];
        snprintf(path, sizeof path, "%s/.config/jt/%s", home, APPEARANCE_CONFIG);
        FILE *file = fopen(path, "r");
        if (file) {
            char line[256];
            while (fgets(line, sizeof line, file)) {
                char *text = line;
                while (*text == ' ' || *text == '\t') text++;
                char *end = text + strlen(text);
                while (end > text && (end[-1] == '\n' || end[-1] == '\r' ||
                                      end[-1] == ' ' || end[-1] == '\t')) {
                    *--end = '\0';
                }
                if (!*text || *text == '#') continue;
                char *key = "";
                char *value = text;
                char *equals = strchr(text, '=');
                if (equals) {
                    *equals = '\0';
                    key = text;
                    value = equals + 1;
                    char *key_end = key + strlen(key);
                    while (key_end > key && (key_end[-1] == ' ' ||
                                             key_end[-1] == '\t')) {
                        *--key_end = '\0';
                    }
                    while (*value == ' ' || *value == '\t') value++;
                }
                if (!*value) continue;
                if (!*key || !strcmp(key, "accent_border_animation") ||
                    !strcmp(key, "jtlabwc_border_anim_enabled")) {
                    a->border_anim_enabled = appearance_config_bool(value);
                } else if (!strcasecmp(key, "icon_theme")) {
                    snprintf(a->icon_theme, sizeof a->icon_theme, "%s", value);
                }
            }
            fclose(file);
        }
    }

    if (strcmp(old_theme, a->icon_theme) != 0) {
        for (int i = 0; i < a->n_icons; i++) {
            if (a->icons[i].sf) { cairo_surface_destroy(a->icons[i].sf); a->icons[i].sf = NULL; }
            a->icons[i].name[0] = 0;
        }
        a->n_icons = 0;
        a->dirty = 1;
    }

    if (!a->border_anim_enabled) {
        a->post_sel_anim_start = -1;
        appearance_menu_stop_lap(a->menu);
        a->dirty = 1;
    }
}

/* ------------------------------------------------------------------ */
/*  Live control socket                                                */
/* ------------------------------------------------------------------ */

static void ctl_path(char *buf, size_t n)
{
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !rt[0]) rt = "/tmp";
    snprintf(buf, n, "%s/jtfiles-ctl.sock", rt);
}

/* Re-read /etc/jt/fonts.conf after jtsettings writes it. Every cached font
 * description embeds the family, so drop the cache and repaint on a change. */
static void fonts_reload(App *a)
{
    char old[sizeof(g_font_family)];
    snprintf(old, sizeof old, "%s", g_font_family);

    if (!fonts_config_load() || strcmp(old, g_font_family) == 0)
        return;

    font_cache_clear();
    icon_cache_clear(a);
    menu_mark_dirty(a->menu);
    a->dirty = 1;
}

static void ctl_handle_line(App *a, char *line)
{
    while (*line == ' ' || *line == '\t') line++;
    size_t n = strlen(line);
    while (n && (line[n - 1] == ' ' || line[n - 1] == '\t' ||
                 line[n - 1] == '\r' || line[n - 1] == '\n')) line[--n] = '\0';
    if (!strcmp(line, "quit")) { a->quit = 1; return; }
    if (!strcmp(line, "reload")) { appearance_config_load(a); return; }
    if (!strcmp(line, "fonts")) { fonts_reload(a); return; }
    if (!strncmp(line, "rainbow", 7) &&
        (line[7] == '\0' || line[7] == ' ' || line[7] == '\t')) {
        const char *arg = line + 7;
        while (*arg == ' ' || *arg == '\t') arg++;
        int on;
        if (!*arg || !strcmp(arg, "toggle"))
            on = !rainbow_mode;
        else if (!strcmp(arg, "on"))
            on = 1;
        else if (!strcmp(arg, "off"))
            on = 0;
        else
            return;
        rainbow_set(on, mono_sec());
        accent_visual_refresh(a);
        return;
    }
    if (!strncmp(line, "accent", 6) && (line[6] == ' ' || line[6] == '\t')) {
        const char *arg = line + 6;
        while (*arg == ' ' || *arg == '\t') arg++;
        unsigned rgb;
        if (accent_parse(arg, &rgb)) accent_propagate(a, rgb);
    }
}

static void ctl_close_client(App *a)
{
    if (a->ctl_client_fd >= 0) { close(a->ctl_client_fd); a->ctl_client_fd = -1; }
    a->ctl_len = 0;
}

static void ctl_process(App *a, int flush)
{
    size_t start = 0;
    for (size_t i = 0; i < a->ctl_len; i++) {
        if (a->ctl_buf[i] == '\n') {
            a->ctl_buf[i] = '\0';
            ctl_handle_line(a, a->ctl_buf + start);
            start = i + 1;
        }
    }
    if (start > 0) {
        memmove(a->ctl_buf, a->ctl_buf + start, a->ctl_len - start);
        a->ctl_len -= start;
    }
    if (flush && a->ctl_len > 0) {
        a->ctl_buf[a->ctl_len] = '\0';
        ctl_handle_line(a, a->ctl_buf);
        a->ctl_len = 0;
    }
}

static void ctl_read_client(App *a)
{
    char buf[128];
    for (int budget = 32; budget > 0; budget--) {
        ssize_t n = read(a->ctl_client_fd, buf, sizeof buf);
        if (n > 0) {
            size_t room = sizeof a->ctl_buf - 1 - a->ctl_len;
            if ((size_t)n > room) { ctl_close_client(a); return; }
            memcpy(a->ctl_buf + a->ctl_len, buf, (size_t)n);
            a->ctl_len += (size_t)n;
            ctl_process(a, 0);
            continue;
        }
        if (n == 0) { ctl_process(a, 1); ctl_close_client(a); return; }
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            ctl_process(a, 1);
            ctl_close_client(a);
        }
        return;
    }
}

static void ctl_accept(App *a)
{
    for (int budget = 8; budget > 0; budget--) {
        int fd = accept4(a->ctl_fd, NULL, NULL,
                         SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) { if (errno == EINTR) continue; break; }
        if (a->ctl_client_fd >= 0) { close(fd); continue; }
        a->ctl_client_fd = fd;
        a->ctl_len = 0;
    }
}

static int ctl_start(App *a)
{
    char path[256];
    ctl_path(path, sizeof path);
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof addr.sun_path) return 0;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) { perror("jtfiles: control socket"); return 0; }
    mode_t old = umask(0077);
    int bound = bind(fd, (struct sockaddr *)&addr, sizeof addr);
    umask(old);
    if (bound < 0 && errno == EADDRINUSE) {
        /* Another instance may already own a live socket. Probe it before
         * replacing the path: stealing it would leave the first instance
         * unreachable by jtfilesctl. */
        int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        int live = 0;
        if (probe >= 0) {
            live = connect(probe, (struct sockaddr *)&addr, sizeof addr) == 0;
            close(probe);
        }
        if (live) { close(fd); return 0; }  /* run without our own socket */
        unlink(path);                        /* stale socket: safe to replace */
        old = umask(0077);
        bound = bind(fd, (struct sockaddr *)&addr, sizeof addr);
        umask(old);
    }
    if (bound < 0) {
        fprintf(stderr, "jtfiles: cannot bind %s: %s\n", path, strerror(errno));
        close(fd);
        return 0;
    }
    if (listen(fd, 4) < 0) { close(fd); unlink(path); return 0; }
    a->ctl_fd = fd;
    return 1;
}

static void ctl_cleanup(App *a)
{
    ctl_close_client(a);
    if (a->ctl_fd >= 0) {
        struct stat st;
        int have_st = fstat(a->ctl_fd, &st) == 0;
        close(a->ctl_fd);
        a->ctl_fd = -1;
        if (have_st) {
            char path[256];
            ctl_path(path, sizeof path);
            struct stat pst;
            /* Only remove the path if it still points to our socket; a newer
             * instance may have legitimately replaced it after we bound. */
            if (stat(path, &pst) == 0 &&
                pst.st_dev == st.st_dev && pst.st_ino == st.st_ino)
                unlink(path);
        }
    }
}

/* ------------------------------------------------------------------ */
/*  Remembered state                                                   */
/* ------------------------------------------------------------------ */

static void state_path(char *out, size_t n)
{
    const char *base = getenv("XDG_STATE_HOME");
    if (base && *base) { snprintf(out, n, "%s/jt/jtfiles.conf", base); return; }
    const char *home = getenv("HOME");
    if (!home || !*home) home = ".";
    snprintf(out, n, "%s/.local/state/jt/jtfiles.conf", home);
}

static void state_mkdir_p(const char *path)
{
    char tmp[512];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof tmp) return;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        mkdir(tmp, 0755);
        *p = '/';
    }
    mkdir(tmp, 0755);
}

static void state_load(App *a)
{
    a->state_w = (int)DESIGN_W;
    a->state_h = (int)DESIGN_H;
    a->state_maximized = 0;
    a->sort_by = SORT_NAME;
    a->sort_desc = 0;
    a->group_by = GROUP_NONE;
    a->view = VIEW_DETAILS;
    a->show_hidden = 0;
    char path[512];
    state_path(path, sizeof path);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    FILE *f = fdopen(fd, "r");
    if (!f) { close(fd); return; }
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char key[64], value[384];
        if (sscanf(line, " %63[^= \t] = %383[^\n]", key, value) != 2) continue;
        if (!strcmp(key, "default")) {
            /* Kept for compatibility only. Defaults now come from XDG. */
            continue;
        }
        if (!strcmp(key, "favorite")) {
            if (a->n_favorites < 24 && value[0])
                snprintf(a->favorites[a->n_favorites++], PATH_MAX, "%s", value);
            continue;
        }
        int v = atoi(value);
        if (!strcmp(key, "width") && v > 0 && v <= 16384) a->state_w = v;
        else if (!strcmp(key, "height") && v > 0 && v <= 16384) a->state_h = v;
        else if (!strcmp(key, "maximized")) a->state_maximized = v != 0;
        else if (!strcmp(key, "sort")) a->sort_by = v;
        else if (!strcmp(key, "desc")) a->sort_desc = v != 0;
        else if (!strcmp(key, "group")) a->group_by = v;
        else if (!strcmp(key, "view")) a->view = v;
        else if (!strcmp(key, "hidden")) a->show_hidden = v != 0;
    }
    fclose(f);
}

static void state_save(App *a)
{
    if (a->state_w <= 0 || a->state_h <= 0) return;
    char path[512];
    state_path(path, sizeof path);
    char dir[512];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) { *slash = '\0'; state_mkdir_p(dir); }

    /* Preserve old default= lines verbatim so no data is destroyed when we
     * rewrite the state file for unrelated settings.  They are no longer
     * read: XDG mimeapps.list is now the only default-app source. */
    char old_defaults[64][512];
    int n_old_defaults = 0;
    FILE *old = fopen(path, "r");
    if (old) {
        char line[512];
        while (fgets(line, sizeof line, old) &&
               n_old_defaults < (int)(sizeof old_defaults / sizeof old_defaults[0]))
            if (!strncmp(line, "default=", 8))
                snprintf(old_defaults[n_old_defaults++], sizeof old_defaults[0],
                         "%s", line);
        fclose(old);
    }

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
                  0600);
    if (fd < 0) return;
    FILE *f = fdopen(fd, "w");
    if (!f) { close(fd); return; }
    fprintf(f, "width=%d\nheight=%d\nmaximized=%d\n", a->state_w, a->state_h,
            a->state_maximized ? 1 : 0);
    fprintf(f, "sort=%d\ndesc=%d\ngroup=%d\nview=%d\nhidden=%d\n",
            a->sort_by, a->sort_desc ? 1 : 0, a->group_by, a->view,
            a->show_hidden ? 1 : 0);
    for (int i = 0; i < a->n_favorites; i++)
        fprintf(f, "favorite=%s\n", a->favorites[i]);
    for (int i = 0; i < n_old_defaults; i++)
        fputs(old_defaults[i], f);
    fclose(f);
}

static int menu_done_node(Menu *m, void *ctx)
{
    (void)ctx;
    return m->done;
}

/* Check the whole tree before closing it. Closing from inside the recursion
 * would free the Menu whose item array the caller is still walking. */
static int menu_tree_done(const Menu *m)
{
    return menu_tree_walk((Menu *)m, menu_done_node, NULL);
}

static void menu_handle_done(App *a, Menu *m)
{
    if (menu_tree_done(m)) menu_close_tree(a);
}

static int pump_events(App *a, int timeout_ms)
{
    if (wl_display_dispatch_pending(a->display) < 0)
        return -1;

    int want_write = 0;
    if (wl_display_flush(a->display) < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            return -1;
        want_write = 1;
    }

    /* Let GLib tell us which D-Bus descriptors to poll, using the same
     * poll(2) call as the Wayland and helper-pipe fds below. */
    GPollFD *dbus_fds = NULL;
    gint n_dbus_fds = 0, dbus_timeout = -1, max_priority = 0;
    gboolean dbus_ready = FALSE, dbus_acquired = FALSE;
    if (a->dbus_ctx && (dbus_acquired = g_main_context_acquire(a->dbus_ctx))) {
        dbus_ready = g_main_context_prepare(a->dbus_ctx, &max_priority);
        n_dbus_fds = g_main_context_query(a->dbus_ctx, max_priority,
                                          &dbus_timeout, NULL, 0);
        dbus_fds = g_new0(GPollFD, n_dbus_fds > 0 ? (guint)n_dbus_fds : 1);
        if (n_dbus_fds > 0)
            g_main_context_query(a->dbus_ctx, max_priority, &dbus_timeout,
                                 dbus_fds, n_dbus_fds);
        if (dbus_ready || dbus_timeout == 0)
            timeout_ms = 0;
        else if (dbus_timeout > 0 &&
                 (timeout_ms < 0 || dbus_timeout < timeout_ms))
            timeout_ms = dbus_timeout;
    }

    struct pollfd fds[64];
    int write_idx[16];
    int n_write_fds = 0;
    int nfds = 0;

    int wl_idx = nfds;
    fds[nfds].fd = wl_display_get_fd(a->display);
    fds[nfds].events = POLLIN | (want_write ? POLLOUT : 0);
    fds[nfds].revents = 0;
    nfds++;

    int ctl_idx = -1, client_idx = -1, thumb_idx = -1, search_idx = -1;
    int ino_idx = -1, clip_idx = -1, dbus_first = -1;
    if (a->ctl_fd >= 0) {
        ctl_idx = nfds;
        fds[nfds].fd = a->ctl_fd;
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        nfds++;
    }
    if (a->ctl_client_fd >= 0) {
        client_idx = nfds;
        fds[nfds].fd = a->ctl_client_fd;
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        nfds++;
    }
    if (a->xfer.active && a->xfer.fd >= 0) {
        fds[nfds].fd = a->xfer.fd;
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        nfds++;
    }
    if (thumb_wake[0] >= 0) {
        thumb_idx = nfds;
        fds[nfds].fd = thumb_wake[0];
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        nfds++;
    }
    if (search_wake[0] >= 0) {
        search_idx = nfds;
        fds[nfds].fd = search_wake[0];
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        nfds++;
    }
    if (a->ino_fd >= 0) {
        ino_idx = nfds;
        fds[nfds].fd = a->ino_fd;
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        nfds++;
    }
    if (a->clip_read.fd >= 0) {
        clip_idx = nfds;
        fds[nfds].fd = a->clip_read.fd;
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        nfds++;
    }

    if (dbus_fds && n_dbus_fds > 0 &&
        nfds + n_dbus_fds <= (int)G_N_ELEMENTS(fds)) {
        dbus_first = nfds;
        for (int i = 0; i < n_dbus_fds; i++) {
            fds[nfds].fd = dbus_fds[i].fd;
            fds[nfds].events = dbus_fds[i].events;
            fds[nfds].revents = 0;
            dbus_fds[i].revents = 0;
            nfds++;
        }
    }

    /* Keep pasting into other apps from blocking our Wayland event loop. */
    for (ClipWrite *w = a->clip_writes; w && n_write_fds < 16; w = w->next) {
        write_idx[n_write_fds++] = nfds;
        fds[nfds].fd = w->fd;
        fds[nfds].events = POLLOUT;
        fds[nfds].revents = 0;
        nfds++;
    }

    if (clip_idx >= 0) {
        double left = a->clip_read.deadline - mono_sec();
        int ms = left <= 0.0 ? 0 : (int)(left * 1000.0);
        if (ms < timeout_ms || timeout_ms < 0) timeout_ms = ms;
    }
    if (a->xfer.active && a->xfer.show_pending) {
        double left = a->xfer.show_at - mono_sec();
        int ms = left <= 0.0 ? 0 : (int)(left * 1000.0);
        if (ms < timeout_ms || timeout_ms < 0) timeout_ms = ms;
    }
    if (a->repeat_active) {
        double left = a->repeat_at - mono_sec();
        int ms = left <= 0.0 ? 0 : (int)(left * 1000.0);
        if (ms < timeout_ms || timeout_ms < 0) timeout_ms = ms;
    }
    if (a->searching) {
        double left = a->caret_next - mono_sec();
        int ms = left <= 0.0 ? 0 : (int)(left * 1000.0);
        if (ms < timeout_ms || timeout_ms < 0) timeout_ms = ms;
    }

    int ret = poll(fds, (nfds_t)nfds, timeout_ms);
    int poll_errno = errno;
    if (dbus_acquired) {
        for (int i = 0; i < n_dbus_fds; i++)
            dbus_fds[i].revents = dbus_first >= 0 ?
                                  (gushort)fds[dbus_first + i].revents : 0;
        g_main_context_check(a->dbus_ctx, max_priority, dbus_fds, n_dbus_fds);
        g_main_context_dispatch(a->dbus_ctx);
        g_main_context_release(a->dbus_ctx);
        g_free(dbus_fds);
        jobs_dispatch(a);
    }
    if (ret < 0) return poll_errno == EINTR ? 0 : -1;

    if (fds[wl_idx].revents & POLLOUT) {
        if (wl_display_flush(a->display) < 0 && errno != EAGAIN &&
            errno != EWOULDBLOCK)
            return -1;
    }
    if (fds[wl_idx].revents & (POLLERR | POLLHUP | POLLNVAL))
        return -1;
    if (fds[wl_idx].revents & POLLIN) {
        if (wl_display_dispatch(a->display) < 0) return -1;
    }
    if (ctl_idx >= 0 && (fds[ctl_idx].revents & POLLIN))
        ctl_accept(a);
    if (client_idx >= 0 && (fds[client_idx].revents & (POLLIN | POLLHUP | POLLERR)))
        ctl_read_client(a);

    xfer_poll(a);
    xfer_window_maybe_open(a);
    if (clip_idx >= 0 &&
        (fds[clip_idx].revents || a->clip_read.fd >= 0))
        clip_read_drain(a);
    for (int i = 0; i < n_write_fds; i++) {
        short re = fds[write_idx[i]].revents;
        if (re & (POLLOUT | POLLERR | POLLHUP | POLLNVAL))
            clip_write_poll(a, fds[write_idx[i]].fd);
    }
    if (ino_idx >= 0 && (fds[ino_idx].revents &
                         (POLLIN | POLLERR | POLLHUP)))
        watch_drain(a);
    if (thumb_idx >= 0 && (fds[thumb_idx].revents & POLLIN)) {
        thumb_wake_drain();
        thumb_collect(a);
    }
    if (search_idx >= 0 && (fds[search_idx].revents & POLLIN))
        search_collect(a);
    menu_handle_done(a, a->menu);
    return 0;
}

static void menu_draw_tree(App *a, Menu *m)
{
    if (!m) return;
    if (m->dirty) {
        m->dirty = 0;
        menu_draw(a, m);
    }
    for (int i = 0; i < m->n; i++)
        if (m->items[i].sub)
            menu_draw_tree(a, m->items[i].sub);
}

static void app_cleanup(App *a)
{
    g_app_signal = NULL;
    menu_close_tree(a);
    menu_retired_cleanup(a);
    ctl_cleanup(a);

    if (a->ino_fd >= 0) { close(a->ino_fd); a->ino_fd = -1; }
    a->ino_wd = -1;

    if (a->xfer.fd >= 0) { close(a->xfer.fd); a->xfer.fd = -1; }
    if (a->xfer.pid > 0) {
        kill(a->xfer.pid, SIGTERM);
        waitpid(a->xfer.pid, NULL, 0);
        a->xfer.pid = 0;
    }
    xfer_window_close(a);
    dialog_window_close(a);

    for (unsigned i = 0; i < sizeof a->jobs / sizeof a->jobs[0]; i++) {
        Job *j = &a->jobs[i];
        if (j->active && j->cancel) g_cancellable_cancel(j->cancel);
    }
    if (a->dbus_ctx) {
        /* Let cancellation callbacks run before we drop the proxies. */
        for (int spin = 0; spin < 100; spin++) {
            int active = 0;
            for (unsigned i = 0; i < sizeof a->jobs / sizeof a->jobs[0]; i++)
                active += a->jobs[i].active && !a->jobs[i].done;
            if (!active) break;
            g_main_context_iteration(a->dbus_ctx, FALSE);
        }
    }
    for (unsigned i = 0; i < sizeof a->jobs / sizeof a->jobs[0]; i++)
        job_release(&a->jobs[i]);

    if (a->udisks) { g_object_unref(a->udisks); a->udisks = NULL; }
    if (a->dbus_ctx) {
        g_main_context_pop_thread_default(a->dbus_ctx);
        g_main_context_unref(a->dbus_ctx);
        a->dbus_ctx = NULL;
    }

    search_thread_stop();
    thumb_stop_worker();
    icon_cache_clear(a);
    for (int i = 0; i < THUMB_CACHE_MAX; i++) {
        if (a->thumbs[i].sf) cairo_surface_destroy(a->thumbs[i].sf);
        a->thumbs[i].sf = NULL;
    }
    glow_destroy();
    g_glow_accent = 0;
    if (a->measure) { cairo_destroy(a->measure); a->measure = NULL; }
    if (a->measure_surf) {
        cairo_surface_destroy(a->measure_surf);
        a->measure_surf = NULL;
    }

    if (a->frame_cb) {
        wl_callback_destroy(a->frame_cb);
        a->frame_cb = NULL;
    }
    for (int i = 0; i < NBUFS; i++)
        shm_buffer_destroy(&a->bufs[i]);

    if (a->xkb_state) { xkb_state_unref(a->xkb_state); a->xkb_state = NULL; }
    if (a->xkb_keymap) { xkb_keymap_unref(a->xkb_keymap); a->xkb_keymap = NULL; }
    if (a->xkb_ctx) { xkb_context_unref(a->xkb_ctx); a->xkb_ctx = NULL; }

    release_seat(a);
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (!a->outputs[i].output) continue;
        wl_output_destroy(a->outputs[i].output);
        a->outputs[i].output = NULL;
    }
    if (a->decoration) {
        zxdg_toplevel_decoration_v1_destroy(a->decoration);
        a->decoration = NULL;
    }
    if (a->toplevel) { xdg_toplevel_destroy(a->toplevel); a->toplevel = NULL; }
    if (a->xdg_surface) { xdg_surface_destroy(a->xdg_surface); a->xdg_surface = NULL; }
    if (a->surface) { wl_surface_destroy(a->surface); a->surface = NULL; }
    if (a->icon_manager) {
        xdg_toplevel_icon_manager_v1_destroy(a->icon_manager);
        a->icon_manager = NULL;
    }
    if (a->deco_manager) {
        zxdg_decoration_manager_v1_destroy(a->deco_manager);
        a->deco_manager = NULL;
    }
    if (a->cursor_manager) {
        wp_cursor_shape_manager_v1_destroy(a->cursor_manager);
        a->cursor_manager = NULL;
    }
    if (a->wm_base) { xdg_wm_base_destroy(a->wm_base); a->wm_base = NULL; }
    if (a->shm) { wl_shm_destroy(a->shm); a->shm = NULL; }
    if (a->registry) { wl_registry_destroy(a->registry); a->registry = NULL; }
    if (a->display) { wl_display_disconnect(a->display); a->display = NULL; }

    for (int i = 0; i < a->hist_n; i++) free(a->hist[i]);
    free(a->ents);
    free(a->dir_ents);
    free(a->search_ents);
    free(a->selected);
}

static void on_signal(int sig)
{
    (void)sig;
    if (g_app_signal) g_app_signal->signal_quit = 1;
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [PATH] [--select FILE] [--accent #RRGGBB] [rainbow] [COLOR]\n"
            "\n"
            "Wayland file manager with native icons and drive mount/unmount.\n"
            "Right-click for the Windows 10 style context menu.\n"
            "  --select FILE  open FILE's folder and highlight FILE\n"
            "                 (a FILE given as PATH is selected too)\n"
            "  rainbow        cycle the accent through the colour wheel\n"
            "                 (or --rainbow; an explicit colour turns it off)\n"
            "Use jtfilesctl to change the accent while it is running.\n",
            prog);
}

int main(int argc, char **argv)
{
    /* Re-exec'd copy worker: no Wayland, no thumbnail threads, just the
     * length-framed request on stdin and progress on stdout. */
    if (argc >= 2 && !strcmp(argv[1], "--xfer-child")) {
        signal(SIGPIPE, SIG_IGN);
        uint32_t cut32 = 0, n32 = 0;
        if (fread(&cut32, sizeof cut32, 1, stdin) != 1 ||
            fread(&n32, sizeof n32, 1, stdin) != 1 ||
            n32 == 0 || n32 > 64)
            return 1;
        static char srcs[64][PATH_MAX], dsts[64][PATH_MAX];
        for (uint32_t i = 0; i < n32; i++)
            if (!xfer_read_path(srcs[i], sizeof srcs[i]) ||
                !xfer_read_path(dsts[i], sizeof dsts[i]))
                return 1;
        xfer_child(STDOUT_FILENO, (int)cut32, srcs, dsts, (int)n32);
        return 1; /* xfer_child normally _exit()s with its own status */
    }

    /* Re-exec'd trash/permanent-delete worker. Same framing as --xfer-child,
     * but only source paths follow the operation code. */
    if (argc >= 2 && !strcmp(argv[1], "--fs-child")) {
        signal(SIGPIPE, SIG_IGN);
        uint32_t op32 = 0, n32 = 0;
        if (fread(&op32, sizeof op32, 1, stdin) != 1 ||
            fread(&n32, sizeof n32, 1, stdin) != 1 ||
            n32 == 0 || n32 > 64 ||
            (op32 != XOP_TRASH && op32 != XOP_DELETE &&
             op32 != XOP_RESTORE))
            return 1;
        static char paths[64][PATH_MAX];
        for (uint32_t i = 0; i < n32; i++)
            if (!xfer_read_path(paths[i], sizeof paths[i]))
                return 1;
        fs_child(STDOUT_FILENO, (int)op32, paths, (int)n32);
        return 1; /* fs_child normally _exit()s with its own status */
    }

    App app;
    memset(&app, 0, sizeof app);
    app.WIN_W = (double)DESIGN_W;
    app.WIN_H = (double)DESIGN_H;
    app.scale = 1;
    app.ctl_fd = -1;
    app.ino_fd = app.ino_wd = -1;
    app.ctl_client_fd = -1;
    app.xfer.fd = -1;
    app.clip_read.fd = -1;
    app.sel = -1;
    app.anchor = -1;
    app.hist_pos = -1;
    app.sidebar_drive = -1;
    /* Hover targets start empty: 0 would paint the first row and the back
     * arrow as hovered until the pointer first enters the window. */
    app.hover_row = -1;
    app.hover_btn = -1;
    app.hover_side = -1;
    app.side_hov_last = -2;
    app.pointer_x = -1.0;
    app.pointer_y = -1.0;
    app.last_click_t = 0.0;
    app.last_click_row = -1;
    app.thumb_frame = 1;
    app.border_anim_enabled = 0;
    app.ctx_kind = CTX_NONE;
    app.repeat_rate = 50.0;   /* overridden by wl_keyboard.repeat_info */
    app.repeat_delay = 0.25;
    g_app_signal = &app;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);
    thumb_start();
    search_thread_start();

    state_load(&app);
    app.saved_view = app.view;
    if (!accent_cli(&argc, argv)) {
        app_cleanup(&app);
        return 1;
    }
    if (!select_cli(&argc, argv, &app)) {
        app_cleanup(&app);
        return 1;
    }
    if (argc > 1 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        print_usage(argv[0]);
        app_cleanup(&app);
        return 0;
    }

    app.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    app.measure_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    if (app.measure_surf)
        app.measure = cairo_create(app.measure_surf);
    if (!app.xkb_ctx || !app.measure) {
        fprintf(stderr, "jtfiles: cannot initialise input/text backend\n");
        app_cleanup(&app);
        return 1;
    }

    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, "/");
    const char *home = getenv("HOME");
    const char *start = app.cli_start[0] ? app.cli_start :
                        (argc > 1 ? argv[1] : (home && *home ? home : cwd));
    snprintf(app.cwd, sizeof app.cwd, "%s", cwd);
    snprintf(app.path_edit, sizeof app.path_edit, "%s", start);

    fonts_config_load();
    appearance_config_load(&app);
    if (!wayland_start(&app)) {
        app_cleanup(&app);
        return 1;
    }
    ctl_start(&app);
    watch_init(&app);
    udisks_init(&app);

    navigate(&app, start, 1);
    if (app.pending_select[0]) {
        apply_pending_select(&app);
        app.pending_select_stage = 1;
    }
    drive_refresh(&app);
    app.dirty = 1;

    double next_drive_poll = mono_sec() + 15.0;
    double next_accent_poll = mono_sec() + 1.0;
    int animating = 0;
    while (!app.quit && !app.signal_quit) {
        /* The frame callback wakes us at presentation time. Dispatch events
         * first, then advance easing against the freshly-updated targets and
         * paint once. Ticking in frame_done_app instead painted a stale
         * position first and added a full extra frame of latency. */
        int lap_active = post_sel_anim_active(&app) ||
                         menu_tree_anim_active(app.menu) ||
                         dnd_folder_anim_active(&app);
        int timeout_ms = 100;
        if (animating || lap_active) timeout_ms = SEL_LAP_TICK_MS;
        else if (app.search_pending) timeout_ms = SEARCH_SPIN_TICK_MS;
        if (rainbow_mode && timeout_ms > 100) timeout_ms = 100;
        if (pump_events(&app, timeout_ms) < 0) break;

        if (accent_tick(mono_sec()))
            accent_visual_refresh(&app);
        keyboard_repeat_tick(&app);
        caret_tick(&app);
        if (app.search_pending) app.dirty = 1;   /* advance the spinner */
        watch_tick(&app);
        if (app.status[0] && mono_sec() - app.status_t >= 8.0) {
            app.status[0] = '\0';
            app.dirty = 1;
        }
        if (app.drives_dirty) {
            app.drives_dirty = 0;
            drive_refresh(&app);
        }
        if (mono_sec() >= next_drive_poll) {
            next_drive_poll = mono_sec() + 15.0;
            drive_refresh(&app);
        }
        if (mono_sec() >= next_accent_poll) {
            next_accent_poll = mono_sec() + 1.0;
            accent_conf_poll(&app);
        }

        menu_tree_tick(app.menu, mono_sec());
        if (side_hover_tick(&app)) animating = 1;
        if (post_sel_anim_tick(&app)) animating = 1;
        if (dnd_folder_anim_active(&app)) {
            dnd_folder_anim_tick(&app);
            animating = 1;
        }

        if (app.size_probe) {
            app.size_probe = 0;
            app.dirty = 1;
        }
        if (app.dirty) {
            /* Only clear the bit after a real paint; a failed draw must not
             * silently drop the update. */
            if (app_draw(&app)) app.dirty = 0;
        }
        menu_draw_tree(&app, app.menu);
        if (app.xfer.active) xfer_draw(&app);
        if (app.dialog.type) dialog_window_draw(&app);
    }

    state_save(&app);
    app_cleanup(&app);
    return 0;
}
