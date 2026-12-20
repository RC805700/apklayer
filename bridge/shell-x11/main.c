/* apklayer-shell on X11: X connection, extension setup, the socket listener and the
 * single-threaded poll loop. The app<->shell side is ../shell/client.c, unchanged. */
#include "x11shell.h"
#include <xcb/xcb_atom.h>
#include <xcb/dri3.h>
#include <xcb/present.h>
#include <xcb/randr.h>
#include <xcb/shm.h>
#include <xcb/xfixes.h>

xcb_connection_t *xc;
xcb_screen_t *screen;
xcb_window_t root_window;
struct window windows[MAX_WINDOWS];
struct client clients[MAX_CLIENTS];
struct window *pointer_focus, *keyboard_focus;
uint32_t last_input_serial;
int output_refresh_mhz = 60000, output_w, output_h;
int debug_input;
void *text_mgr;   /* no zwp_text_input_v3 on X11 */
int have_dri3, have_present, have_shm, have_randr;
uint8_t dri3_base, present_base;

xcb_atom_t atom_wm_delete, atom_wm_name, atom_net_wm_name, atom_utf8,
           atom_net_wm_state, atom_net_wm_state_fullscreen, atom_net_wm_state_max_v,
           atom_net_wm_state_max_h, atom_net_active, atom_net_frame_extents,
           atom_wm_class, atom_net_wm_window_type, atom_net_wm_pid,
           atom_clipboard, atom_primary, atom_targets, atom_string, atom_uri_list;

static const char *atom_names[] = {
    "WM_DELETE_WINDOW", "WM_NAME", "_NET_WM_NAME", "UTF8_STRING",
    "_NET_WM_STATE", "_NET_WM_STATE_FULLSCREEN", "_NET_WM_STATE_MAXIMIZED_VERT",
    "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_ACTIVE_WINDOW", "_NET_FRAME_EXTENTS",
    "WM_CLASS", "_NET_WM_WINDOW_TYPE", "_NET_WM_PID",
    "CLIPBOARD", "PRIMARY", "TARGETS", "STRING", "text/uri-list"
};
static xcb_atom_t *atom_vars[] = {
    &atom_wm_delete, &atom_wm_name, &atom_net_wm_name, &atom_utf8,
    &atom_net_wm_state, &atom_net_wm_state_fullscreen, &atom_net_wm_state_max_v,
    &atom_net_wm_state_max_h, &atom_net_active, &atom_net_frame_extents,
    &atom_wm_class, &atom_net_wm_window_type, &atom_net_wm_pid,
    &atom_clipboard, &atom_primary, &atom_targets, &atom_string, &atom_uri_list
};

static void intern_atoms(void)
{
    xcb_intern_atom_cookie_t c[sizeof atom_names / sizeof *atom_names];
    for (size_t i = 0; i < sizeof c / sizeof *c; i++) c[i] = xcb_intern_atom(xc, 0, strlen(atom_names[i]), atom_names[i]);
    for (size_t i = 0; i < sizeof c / sizeof *c; i++) {
        xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(xc, c[i], NULL);
        if (r) *atom_vars[i] = r->atom;
        free(r);
    }
}

static xcb_extension_t *exts[] = { &xcb_dri3_id, &xcb_present_id, &xcb_shm_id, &xcb_randr_id, &xcb_xfixes_id };
static void init_extensions(void)
{
    const xcb_query_extension_reply_t *r = xcb_get_extension_data(xc, exts[0]);
    have_dri3 = r && r->present; dri3_base = r ? r->first_event : 0;
    r = xcb_get_extension_data(xc, exts[1]);
    /* Servers without CompleteNotify events (Xvfb's Present 1.0) still accept
     * PresentPixmap, but we cannot use it for buffer release or vsync there. */
    have_present = r && r->present && r->first_event != 0;
    present_base = r ? r->first_event : 0;
    r = xcb_get_extension_data(xc, exts[2]); have_shm = r && r->present;
    r = xcb_get_extension_data(xc, exts[3]); have_randr = r && r->present;
}

/* The screen's refresh (RandR modes), used until Present's complete events refine it. */
static void read_refresh(void)
{
    output_w = screen->width_in_pixels;
    output_h = screen->height_in_pixels;
    if (!have_randr) return;
    xcb_randr_get_screen_resources_reply_t *r = xcb_randr_get_screen_resources_reply(xc,
        xcb_randr_get_screen_resources(xc, root_window), NULL);
    if (!r) return;
    xcb_randr_mode_info_t *m = xcb_randr_get_screen_resources_modes(r);
    double best = 0;
    for (int i = 0; i < xcb_randr_get_screen_resources_modes_length(r); i++)
        if (m[i].htotal && m[i].vtotal && m[i].dot_clock) {
            double hz = m[i].dot_clock * 1000.0 / (m[i].htotal * m[i].vtotal);
            if (hz > 20 && hz < 400 && hz > best) best = hz;
        }
    if (best > 0) output_refresh_mhz = (int)(best * 1000);
    free(r);
}

static int listen_socket(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof addr.sun_path) {
        fprintf(stderr, "[x11-shell] socket path too long: %s\n", path);
        exit(1);
    }
    strcpy(addr.sun_path, path);
    unlink(path);
    if (fd < 0 || bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0 || listen(fd, 8) < 0) {
        fprintf(stderr, "[x11-shell] cannot listen on %s: %s\n", path, strerror(errno));
        exit(1);
    }
    chmod(path, 0666);  /* as in the Wayland shell: the runtime directory is the gate */
    return fd;
}

static void window_event(xcb_generic_event_t *ev)
{
    uint8_t type = ev->response_type & 0x7f;
    if (type == XCB_CONFIGURE_NOTIFY) {
        xcb_configure_notify_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->event);
        if (w && (e->width != w->client_w || e->height != w->client_h)) {
            w->client_w = e->width; w->client_h = e->height;
            w->shown_lw = e->width;
            window_send_configure(w);
        }
    } else if (type == XCB_CLIENT_MESSAGE) {
        xcb_client_message_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->window);
        if (w && e->type == atom_wm_delete && !w->proxy) window_close(w);
    } else if (type == XCB_FOCUS_IN || type == XCB_FOCUS_OUT) {
        xcb_focus_in_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->event);
        if (w) {
            int on = type == XCB_FOCUS_IN;
            keyboard_focus = on ? w : (keyboard_focus == w ? NULL : keyboard_focus);
            window_focus(w, on);
        }
    } else if (type == XCB_MAP_NOTIFY) {
        xcb_map_notify_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->event);
        if (w) window_send_configure(w);
    }
}

int main(int argc, char **argv)
{
    int query_display = argc == 2 && !strcmp(argv[1], "--display-info");
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt) { fprintf(stderr, "[x11-shell] XDG_RUNTIME_DIR is not set\n"); return 1; }
    char dir[512], path[600];
    snprintf(dir, sizeof dir, "%s/apklayer", rt);
    mkdir(dir, 0700);
    snprintf(path, sizeof path, "%s/shell.sock", dir);
    const char *own = getenv("APKLAYER_SHELL");
    if (own && *own) snprintf(path, sizeof path, "%s", own);

    signal(SIGPIPE, SIG_IGN);
    const char *dbg = getenv("APKLAYER_DEBUG_INPUT");
    debug_input = dbg && !strcmp(dbg, "1");
    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].fd = -1;

    xc = xcb_connect(NULL, NULL);
    if (!xc || xcb_connection_has_error(xc)) { fprintf(stderr, "[x11-shell] no X11 display (DISPLAY)\n"); return 1; }
    screen = xcb_get_setup(xc) ? xcb_setup_roots_iterator(xcb_get_setup(xc)).data : NULL;
    if (!screen) { fprintf(stderr, "[x11-shell] no screen\n"); return 1; }
    root_window = screen->root;
    intern_atoms();
    init_extensions();
    read_refresh();
    if (query_display) {
        printf("density 160\nmobile 0\noutput %dx%d px 0x0 mm scale 100%%\n", output_w, output_h);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--compositor-gpu")) {
        /* DRI3 has no "main device" query; report the render node the X server uses via libdrm. */
        printf("x11\n"); return 0;
    }

    input_init();
    clipboard_init();
    gamepad_init();
    vsync_init();
    int lfd = listen_socket(path);
    fprintf(stderr, "[x11-shell] listening on %s (X11: DRI3 %d, Present %d, SHM %d, RandR %d)\n",
            path, have_dri3, have_present, have_shm, have_randr);
    const char *ready = getenv("APKLAYER_SHELL_READY_FD");
    if (ready) {
        int rfd = atoi(ready);
        if (write(rfd, "1", 1) < 0) fprintf(stderr, "[x11-shell] readiness pipe: %s\n", strerror(errno));
        close(rfd);
        unsetenv("APKLAYER_SHELL_READY_FD");
    }

    int xfd = xcb_get_file_descriptor(xc);
    for (;;) {
        struct pollfd pfd[2 + CLIPBOARD_FDS + GAMEPAD_FDS + MAX_CLIENTS];
        struct client *who[2 + CLIPBOARD_FDS + GAMEPAD_FDS + MAX_CLIENTS];
        int n = 0;
        xcb_flush(xc);
        pfd[n++] = (struct pollfd){ .fd = xfd, .events = POLLIN };
        pfd[n++] = (struct pollfd){ .fd = lfd, .events = POLLIN };
        clipboard_pollfds(pfd + n); n += CLIPBOARD_FDS;
        gamepad_pollfds(pfd + n);  n += GAMEPAD_FDS;
        int cbase = n;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd < 0) continue;
            who[n] = &clients[i];
            pfd[n++] = (struct pollfd){ .fd = clients[i].fd, .events = (short)(POLLIN | (clients[i].pend_len ? POLLOUT : 0)) };
        }
        int timeout = vsync_timeout();
        display_refresh_poll();
        if (poll(pfd, (nfds_t)n, timeout) < 0 && errno != EINTR) break;

        if (pfd[0].revents & POLLIN) {
            xcb_generic_event_t *ev;
            while ((ev = xcb_poll_for_event(xc))) {
                uint8_t t = ev->response_type;
                if (t == 0) {
                    xcb_generic_error_t *er = (void *)ev;
                    fprintf(stderr, "[x11-shell] X error %u (opcode %u/%u, resource %u)\n",
                            er->error_code, er->major_code, er->minor_code, er->resource_id);
                } else if (t == present_base + XCB_PRESENT_COMPLETE_NOTIFY) {
                    if (getenv("APKLAYER_DEBUG_INPUT")) fprintf(stderr, "[x11-shell] present complete serial %u of %u\n",
                        ((xcb_present_complete_notify_event_t *)ev)->serial, ((xcb_present_complete_notify_event_t *)ev)->window);
                    vsync_complete(((xcb_present_complete_notify_event_t *)ev)->serial,
                                   ((xcb_present_complete_notify_event_t *)ev)->ust);
                } else if ((t & 0x7f) == XCB_SELECTION_NOTIFY || (t & 0x7f) == XCB_SELECTION_CLEAR
                           || (t & 0x7f) == XCB_SELECTION_REQUEST || (t & 0x7f) == XCB_PROPERTY_NOTIFY) {
                    clipboard_events(ev);
                } else if ((t & 0x7f) == XCB_KEY_PRESS || (t & 0x7f) == XCB_KEY_RELEASE ||
                           (t & 0x7f) == XCB_BUTTON_PRESS || (t & 0x7f) == XCB_BUTTON_RELEASE ||
                           (t & 0x7f) == XCB_MOTION_NOTIFY || (t & 0x7f) == XCB_ENTER_NOTIFY ||
                           (t & 0x7f) == XCB_LEAVE_NOTIFY || (t & 0x7f) == XCB_FOCUS_IN ||
                           (t & 0x7f) == XCB_FOCUS_OUT) {
                    input_events(ev);
                    window_event(ev);
                } else {
                    if (getenv("APKLAYER_DEBUG_INPUT")) fprintf(stderr, "[x11-shell] event type %u\n", t);
                    window_event(ev);
                }
                free(ev);
            }
        }
        if (xcb_connection_has_error(xc)) { fprintf(stderr, "[x11-shell] X connection lost\n"); break; }
        if (pfd[1].revents & POLLIN) {
            int cfd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
            struct client *c = NULL;
            for (int i = 0; i < MAX_CLIENTS && !c; i++) if (clients[i].fd < 0) c = &clients[i];
            if (c && cfd >= 0) { memset(c, 0, sizeof *c); c->fd = cfd; }
            else if (cfd >= 0) close(cfd);
        }
        clipboard_dispatch(pfd + 2);
        gamepad_dispatch(pfd + 2 + CLIPBOARD_FDS);
        vsync_due();
        for (int i = cbase; i < n; i++) {
            if (who[i]->fd >= 0 && (pfd[i].revents & POLLOUT)) client_flush(who[i]);
            if (who[i]->fd >= 0 && (pfd[i].revents & (POLLIN | POLLHUP | POLLERR))) client_read(who[i]);
        }
    }
    fprintf(stderr, "[x11-shell] X11 connection lost\n");
    return 1;
}
