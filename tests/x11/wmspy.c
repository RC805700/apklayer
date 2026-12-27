/* Test helper: a minimal EWMH window manager for the native X11 shell tests.
 * wmspy DISPLAY
 * Selects root _NET_WM_STATE client messages, prints each as
 *   STATE 0x<win> ADD|REMOVE|TOGGLE <atom> [<atom>]
 * and applies the requested _NET_WM_STATE property and window size (so the shell's
 * CONFIGURE follows maximize/fullscreen/restore). Commands on stdin:
 *   SET 0x<win> FULLSCREEN|MAXIMIZED|NONE [w h]
 * simulate the desktop changing the state on its own (e.g. F11 or leaving fullscreen). */
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xcb/xcb.h>

#define MAXW 128

static xcb_atom_t atom(xcb_connection_t *c, const char *n)
{
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, (uint16_t)strlen(n), n), NULL);
    xcb_atom_t a = r ? r->atom : 0;
    free(r);
    return a;
}

static void print_atom(xcb_connection_t *c, xcb_atom_t a)
{
    if (!a) return;
    xcb_get_atom_name_reply_t *r = xcb_get_atom_name_reply(c, xcb_get_atom_name(c, a), NULL);
    if (r) {
        int n = xcb_get_atom_name_name_length(r);
        fwrite(xcb_get_atom_name_name(r), 1, (size_t)n, stdout);
        free(r);
    } else fprintf(stdout, "%u", (unsigned)a);
}

struct winstate {
    xcb_window_t win;
    int fs, maxv, maxh, big;
    int w, h;
};
static struct winstate wins[MAXW];

static struct winstate *state_for(xcb_connection_t *c, xcb_window_t win)
{
    for (int i = 0; i < MAXW; i++) if (wins[i].win == win) return &wins[i];
    for (int i = 0; i < MAXW; i++) if (!wins[i].win) {
        wins[i].win = win;
        xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(c, xcb_get_geometry(c, win), NULL);
        if (g) { wins[i].w = g->width; wins[i].h = g->height; free(g); }
        return &wins[i];
    }
    return NULL;
}

/* Write _NET_WM_STATE and resize to the output (or back to the window's floating size). */
static void apply(xcb_connection_t *c, struct winstate *s, xcb_atom_t a_state, xcb_atom_t a_full,
                  xcb_atom_t a_maxv, xcb_atom_t a_maxh, int sw, int sh, int force_w, int force_h)
{
    xcb_atom_t atoms[3];
    int n = 0;
    if (s->fs) atoms[n++] = a_full;
    if (s->maxv) atoms[n++] = a_maxv;
    if (s->maxh) atoms[n++] = a_maxh;
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, s->win, a_state, XCB_ATOM_ATOM, 32, (uint32_t)n, atoms);
    int big = s->fs || (s->maxv && s->maxh);
    int tw = force_w > 0 ? force_w : big ? sw : s->w;
    int th = force_h > 0 ? force_h : big ? sh : s->h;
    if (tw > 0 && th > 0 && (big != s->big || force_w > 0)) {
        uint32_t v[2] = { (uint32_t)tw, (uint32_t)th };
        xcb_configure_window(c, s->win, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, v);
    }
    if (!big && force_w > 0) { s->w = force_w; s->h = force_h; }
    s->big = big;
    xcb_flush(c);
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    xcb_connection_t *c = xcb_connect(argv[1], NULL);
    if (xcb_connection_has_error(c)) return 1;
    xcb_screen_t *s = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    xcb_atom_t a_state = atom(c, "_NET_WM_STATE"), a_full = atom(c, "_NET_WM_STATE_FULLSCREEN");
    xcb_atom_t a_maxv = atom(c, "_NET_WM_STATE_MAXIMIZED_VERT"), a_maxh = atom(c, "_NET_WM_STATE_MAXIMIZED_HORZ");
    uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
    xcb_change_window_attributes(c, s->root, XCB_CW_EVENT_MASK, &mask);
    xcb_flush(c);
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("READY\n");

    char line[256];
    for (;;) {
        struct pollfd pfd[2] = { { xcb_get_file_descriptor(c), POLLIN, 0 }, { 0, POLLIN, 0 } };
        poll(pfd, 2, -1);
        xcb_generic_event_t *ev;
        while ((ev = xcb_poll_for_event(c))) {
            if ((ev->response_type & 0x7f) == XCB_CLIENT_MESSAGE) {
                xcb_client_message_event_t *e = (void *)ev;
                if (e->type == a_state) {
                    unsigned op = e->data.data32[0], a0 = e->data.data32[1], a1 = e->data.data32[2];
                    printf("STATE 0x%x %s ", (unsigned)e->window, op == 1 ? "ADD" : op == 0 ? "REMOVE" : "TOGGLE");
                    print_atom(c, a0);
                    if (a1) { putchar(' '); print_atom(c, a1); }
                    putchar('\n');
                    struct winstate *w = state_for(c, e->window);
                    if (w) {
                        unsigned atoms[2] = { a0, a1 };
                        for (int i = 0; i < 2; i++) {
                            int *flag = atoms[i] == a_full ? &w->fs : atoms[i] == a_maxv ? &w->maxv : atoms[i] == a_maxh ? &w->maxh : NULL;
                            if (flag) *flag = op == 1 ? 1 : op == 0 ? 0 : !*flag;
                        }
                        apply(c, w, a_state, a_full, a_maxv, a_maxh, s->width_in_pixels, s->height_in_pixels, 0, 0);
                    }
                }
            }
            free(ev);
        }
        if (pfd[1].revents & POLLIN) {
            if (!fgets(line, sizeof line, stdin)) break;
            char cmd[16], st[16];
            unsigned long wid;
            int fw = 0, fh = 0;
            if (sscanf(line, "%15s %lx %15s %d %d", cmd, &wid, st, &fw, &fh) < 3 || strcmp(cmd, "SET")) continue;
            struct winstate *w = state_for(c, (xcb_window_t)wid);
            if (!w) continue;
            if (!strcmp(st, "FULLSCREEN")) { w->fs = 1; w->maxv = w->maxh = 0; }
            else if (!strcmp(st, "MAXIMIZED")) { w->fs = 0; w->maxv = w->maxh = 1; }
            else if (!strcmp(st, "NONE")) { w->fs = w->maxv = w->maxh = 0; }
            else continue;
            apply(c, w, a_state, a_full, a_maxv, a_maxh, s->width_in_pixels, s->height_in_pixels, fw, fh);
            printf("SET 0x%lx %s\n", wid, st);
        }
    }
    xcb_disconnect(c);
    return 0;
}
