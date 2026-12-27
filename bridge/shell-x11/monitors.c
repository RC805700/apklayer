/* The monitors of the X screen (RandR 1.5: geometry and physical size of each) and what
 * each window's output is: a window on a monitor gets its pixel size, physical size,
 * density and scale; moving it to another monitor reconfigures the app for that output.
 * The scale is the monitor's entry in ~/.config/apklayer/x11-monitors.conf ("<name>=<percent>",
 * names from `xrandr --listmonitors`; "*" is the default) or APKLAYER_X11_MONITOR_SCALE
 * ("<name>=<percent>,..."), else the session's Xft.dpi. */
#include "x11shell.h"
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <xcb/randr.h>
#include <stdlib.h>

/* ---- monitors (RandR 1.5): each window's output is the monitor it is on (size, physical size and density); a move to another monitor reconfigures it ---- */
#define X11_MAX_MONITORS 8
#define X11_MAX_MON_SCALES 24
struct x11_monitor { int x, y, w, h, mmw, mmh, primary, scale; char name[64]; };
static struct x11_monitor monitors[X11_MAX_MONITORS];
static int nmon;
static struct { char name[64]; int scale; } mon_scales[X11_MAX_MON_SCALES];
static int nmon_scales;

static void trim(char *s)
{
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}

/* Lines "<monitor name>=<scale percent>" (or comma separated, as an environment variable): what the user chose. */
static void parse_monitor_scales(char *text)
{
    for (char *line = strtok(text, "\n,"); line; line = strtok(NULL, "\n,")) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        trim(line);
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *name = line, *val = eq + 1;
        trim(name); trim(val);
        if (!*name) continue;
        int scale = atoi(val);
        if (scale < 25 || scale > 400) continue;
        if (nmon_scales == X11_MAX_MON_SCALES) memmove(mon_scales, mon_scales + 1, sizeof mon_scales[0] * (X11_MAX_MON_SCALES - 1)), nmon_scales--;
        snprintf(mon_scales[nmon_scales].name, sizeof mon_scales[0].name, "%s", name);
        mon_scales[nmon_scales++].scale = scale;
    }
}

static void load_monitor_scales(void)
{
    nmon_scales = 0;
    char path[PATH_MAX], buf[4096];
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    if (xdg && *xdg) snprintf(path, sizeof path, "%s/apklayer/x11-monitors.conf", xdg);
    else snprintf(path, sizeof path, "%s/.config/apklayer/x11-monitors.conf", home ? home : "");
    FILE *f = fopen(path, "r");
    if (f) {
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        parse_monitor_scales(buf);
    }
    const char *env = getenv("APKLAYER_X11_MONITOR_SCALE");
    if (env && *env) {
        char copy[1024];
        snprintf(copy, sizeof copy, "%s", env);
        parse_monitor_scales(copy);   /* an environment value wins over the file */
    }
}

static int scale_for_monitor(const char *name)
{
    for (int i = nmon_scales - 1; i >= 0; i--)
        if (!strcmp(mon_scales[i].name, name)) return mon_scales[i].scale;
    for (int i = nmon_scales - 1; i >= 0; i--)
        if (!strcmp(mon_scales[i].name, "*")) return mon_scales[i].scale;
    return 0;
}

void x11_monitors_reload(void)
{
    nmon = 0;
    load_monitor_scales();
    if (have_randr) {
        xcb_randr_get_monitors_reply_t *r = xcb_randr_get_monitors_reply(xc,
            xcb_randr_get_monitors(xc, root_window, 1), NULL);
        if (r) {
            xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(r);
            for (; it.rem && nmon < X11_MAX_MONITORS; xcb_randr_monitor_info_next(&it)) {
                const xcb_randr_monitor_info_t *m = it.data;
                if (m->width <= 0 || m->height <= 0) continue;
                /* Xvfb's RandR monitor can be larger than the root window (1280x1024 on a 1280x800 screen): clip to the screen. */
                int x0 = m->x < 0 ? 0 : m->x, y0 = m->y < 0 ? 0 : m->y;
                int x1 = m->x + (int)m->width > screen->width_in_pixels ? screen->width_in_pixels : m->x + (int)m->width;
                int y1 = m->y + (int)m->height > screen->height_in_pixels ? screen->height_in_pixels : m->y + (int)m->height;
                if (x1 <= x0 || y1 <= y0) continue;
                struct x11_monitor *d = &monitors[nmon++];
                *d = (struct x11_monitor){ x0, y0, x1 - x0, y1 - y0, (int)m->width_in_millimeters, (int)m->height_in_millimeters, m->primary, 0, "" };
                xcb_get_atom_name_reply_t *nr = xcb_get_atom_name_reply(xc, xcb_get_atom_name(xc, m->name), NULL);
                if (nr) { snprintf(d->name, sizeof d->name, "%.*s", xcb_get_atom_name_name_length(nr), xcb_get_atom_name_name(nr)); free(nr); }
                d->scale = d->name[0] ? scale_for_monitor(d->name) : 0;
            }
            free(r);
        }
    }
    if (!nmon) {
        monitors[nmon] = (struct x11_monitor){ 0, 0, screen->width_in_pixels, screen->height_in_pixels,
                                               screen->width_in_millimeters, screen->height_in_millimeters, 1, 0, "screen" };
        monitors[nmon++].scale = scale_for_monitor("screen");
    }
    for (int i = 0; i < nmon; i++) {
        if (!monitors[i].name[0]) snprintf(monitors[i].name, sizeof monitors[i].name, "monitor%d", i);
        if (!monitors[i].scale) monitors[i].scale = scale_for_monitor(monitors[i].name);
    }
}

static int monitor_for_window(const struct window *w);

/* The window's output scale: its monitor's configured scale, else the session's Xft.dpi. */
int window_monitor_scale(const struct window *w)
{
    int i = (w->test_out_idx >= 0 && w->test_out_idx < nmon) ? w->test_out_idx : monitor_for_window(w);
    return monitors[i].scale > 0 ? monitors[i].scale : (output_scale > 0 ? output_scale : 100);
}

static int monitor_for_window(const struct window *w)
{
    int best = 0;
    for (int i = 0; i < nmon; i++) if (monitors[i].primary) best = i;
    if (nmon <= 1 || !w->xwin) return best;   /* not created yet: the primary monitor */
    int x = 0, y = 0;
    xcb_translate_coordinates_reply_t *t = xcb_translate_coordinates_reply(xc,
        xcb_translate_coordinates(xc, w->xwin, root_window, 0, 0), NULL);
    if (t) { x = t->dst_x; y = t->dst_y; free(t); }
    int cx = x + (w->client_w > 0 ? w->client_w : w->w) / 2, cy = y + (w->client_h > 0 ? w->client_h : w->h) / 2;
    for (int i = 0; i < nmon; i++)
        if (cx >= monitors[i].x && cx < monitors[i].x + monitors[i].w && cy >= monitors[i].y && cy < monitors[i].y + monitors[i].h) return i;
    return best;
}

int window_monitor_index(const struct window *w) { return monitor_for_window(w); }
/* Test input (TEST_OUTPUT): the window moved to the index-th monitor, -1: the real one; 0 done, -2 no such monitor. */
int window_test_output(struct window *w, int index)
{
    if (index >= nmon) return -2;
    w->test_out_idx = index;
    window_send_configure(w);
    return 0;
}


/* The window's monitor size in pixels and mm; APKLAYER_OUTPUT_MM/PX simulate a handheld on one screen (tests). */
int window_output_dims(const struct window *w, int *ow, int *oh, int *omw, int *omh)
{
    int i = (w->test_out_idx >= 0 && w->test_out_idx < nmon) ? w->test_out_idx : monitor_for_window(w);
    *ow = monitors[i].w; *oh = monitors[i].h; *omw = monitors[i].mmw; *omh = monitors[i].mmh;
    const char *sim = getenv("APKLAYER_OUTPUT_MM");
    if (sim) { int a, b; if (sscanf(sim, "%dx%d", &a, &b) == 2) { *omw = a; *omh = b; } }
    sim = getenv("APKLAYER_OUTPUT_PX");
    if (sim) { int a, b; if (sscanf(sim, "%dx%d", &a, &b) == 2) { *ow = a; *oh = b; } }
    return i;
}

/* Android's density bucket for a panel (mobile.c's rule): a handheld panel gets its physical density, a monitor 160 * the UI scale. */
int x11_density_dims(int ow, int oh, int mw, int mh, int scale)
{
    static const int dpis[] = { 120, 140, 160, 180, 200, 213, 220, 240, 260, 280, 300, 320, 340, 360, 400, 420, 440, 450, 480, 560, 600, 640 };
    double inches = mw >= 20 && mh >= 20 && ow > 0 && oh > 0 ? hypot(mw, mh) / 25.4 : 0;
    if (inches >= 3 && inches <= 9.5) {
        double dpi = hypot(ow, oh) / inches;
        int best = dpis[0];
        for (size_t i = 0; i < sizeof dpis / sizeof dpis[0]; i++) if (fabs(dpis[i] - dpi) < fabs(best - dpi)) best = dpis[i];
        return best;
    }
    return 160 * (scale > 0 ? scale : 100) / 100;
}

int window_dpi(const struct window *w)
{
    int ow, oh, mw, mh;
    window_output_dims(w, &ow, &oh, &mw, &mh);
    return x11_density_dims(ow, oh, mw, mh, window_scale(w));
}

