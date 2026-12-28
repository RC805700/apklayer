/* apklayer-shell on X11: X connection, extension setup, the socket listener and the
 * single-threaded poll loop. The app<->shell side is ../shell/client.c, unchanged. */
#include "x11shell.h"
#include "appinfo.h"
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
int output_refresh_mhz = 60000, output_w, output_h, output_mm_w, output_mm_h, output_scale = 100;
int debug_input;
void *text_mgr;   /* no zwp_text_input_v3 on X11 */
int have_dri3, have_present, have_shm, have_randr;
uint8_t dri3_base, present_base, present_opcode, randr_base, shm_base;

xcb_atom_t atom_wm_protocols, atom_wm_delete, atom_wm_name, atom_net_wm_name, atom_utf8,
           atom_net_wm_state, atom_net_wm_state_fullscreen, atom_net_wm_state_max_v,
           atom_net_wm_state_max_h, atom_net_wm_state_hidden, atom_wm_state, atom_net_active, atom_net_frame_extents,
           atom_wm_class, atom_net_wm_window_type, atom_net_wm_window_type_dialog, atom_net_wm_icon, atom_net_wm_pid, atom_net_moveresize,
           atom_clipboard, atom_primary, atom_targets, atom_string, atom_uri_list;

static const char *atom_names[] = {
    "WM_PROTOCOLS", "WM_DELETE_WINDOW", "WM_NAME", "_NET_WM_NAME", "UTF8_STRING",
    "_NET_WM_STATE", "_NET_WM_STATE_FULLSCREEN", "_NET_WM_STATE_MAXIMIZED_VERT",
    "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_STATE_HIDDEN", "WM_STATE", "_NET_ACTIVE_WINDOW", "_NET_FRAME_EXTENTS",
    "WM_CLASS", "_NET_WM_WINDOW_TYPE", "_NET_WM_WINDOW_TYPE_DIALOG", "_NET_WM_ICON", "_NET_WM_PID", "_NET_WM_MOVERESIZE",
    "CLIPBOARD", "PRIMARY", "TARGETS", "STRING", "text/uri-list"
};
static xcb_atom_t *atom_vars[] = {
    &atom_wm_protocols, &atom_wm_delete, &atom_wm_name, &atom_net_wm_name, &atom_utf8,
    &atom_net_wm_state, &atom_net_wm_state_fullscreen, &atom_net_wm_state_max_v,
    &atom_net_wm_state_max_h, &atom_net_wm_state_hidden, &atom_wm_state, &atom_net_active, &atom_net_frame_extents,
    &atom_wm_class, &atom_net_wm_window_type, &atom_net_wm_window_type_dialog, &atom_net_wm_icon, &atom_net_wm_pid, &atom_net_moveresize,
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
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(xc, xcb_intern_atom(xc, 0, 16, "RESOURCE_MANAGER"), NULL);
    atom_resource_manager = r ? r->atom : XCB_ATOM_STRING;
    free(r);
}

static xcb_extension_t *exts[] = { &xcb_dri3_id, &xcb_present_id, &xcb_shm_id, &xcb_randr_id, &xcb_xfixes_id };
static uint8_t dri3_opcode;
static void init_extensions(void)
{
    const xcb_query_extension_reply_t *r = xcb_get_extension_data(xc, exts[0]);
    have_dri3 = r && r->present; dri3_base = r ? r->first_event : 0; dri3_opcode = r ? r->major_opcode : 0;
    r = xcb_get_extension_data(xc, exts[1]);
    /* Present's events (CompleteNotify) come as Generic Events (XGE) with the
     * extension's major opcode and event type, not through first_event (which is 0). */
    have_present = r && r->present;
    present_base = r ? r->first_event : 0;
    present_opcode = r ? r->major_opcode : 0;
    r = xcb_get_extension_data(xc, exts[2]); have_shm = r && r->present; shm_base = r ? r->first_event : 0;
    r = xcb_get_extension_data(xc, exts[3]); have_randr = r && r->present; randr_base = r ? r->first_event : 0;
}

/* The screen's mode: size, physical size and refresh (the active CRTC's mode through RandR; the
 * highest refresh mode as a fallback). Read at start and again on a RandR screen change. */
static int outputs_ready;
static void read_refresh(void)
{
    int ow = screen->width_in_pixels, oh = screen->height_in_pixels;
    int omw = screen->width_in_millimeters, omh = screen->height_in_millimeters;
    int refresh = 0;
    xcb_randr_get_screen_resources_reply_t *r = have_randr
        ? xcb_randr_get_screen_resources_reply(xc, xcb_randr_get_screen_resources(xc, root_window), NULL) : NULL;
    if (r) {
        xcb_randr_mode_info_t *modes = xcb_randr_get_screen_resources_modes(r);
        int nm = xcb_randr_get_screen_resources_modes_length(r);
        xcb_randr_output_t *outs = xcb_randr_get_screen_resources_outputs(r);
        int no = xcb_randr_get_screen_resources_outputs_length(r);
        for (int i = 0; i < no && !refresh; i++) {
            xcb_randr_get_output_info_reply_t *oi = xcb_randr_get_output_info_reply(xc,
                xcb_randr_get_output_info(xc, outs[i], r->config_timestamp), NULL);
            if (!oi) continue;
            xcb_randr_crtc_t crtc = oi->crtc;
            free(oi);
            if (crtc == XCB_NONE) continue;
            xcb_randr_get_crtc_info_reply_t *ci = xcb_randr_get_crtc_info_reply(xc,
                xcb_randr_get_crtc_info(xc, crtc, r->config_timestamp), NULL);
            if (!ci) continue;
            xcb_randr_mode_t mode = ci->mode;
            free(ci);
            for (int j = 0; j < nm; j++)
                if (modes[j].id == mode && modes[j].htotal && modes[j].vtotal && modes[j].dot_clock) {
                    double hz = modes[j].dot_clock * 1000.0 / (modes[j].htotal * modes[j].vtotal);
                    if (hz > 20 && hz < 400) refresh = (int)(hz * 1000 + 0.5);
                    break;
                }
        }
        if (!refresh) {
            double best = 0;
            for (int i = 0; i < nm; i++)
                if (modes[i].htotal && modes[i].vtotal && modes[i].dot_clock) {
                    double hz = modes[i].dot_clock * 1000.0 / (modes[i].htotal * modes[i].vtotal);
                    if (hz > 20 && hz < 400 && hz > best) best = hz;
                }
            if (best > 0) refresh = (int)(best * 1000);
        }
        free(r);
    }
    int changed = outputs_ready && (ow != output_w || oh != output_h || omw != output_mm_w || omh != output_mm_h
                                    || (refresh && refresh != output_refresh_mhz));
    if (refresh) output_refresh_mhz = refresh;
    output_w = ow; output_h = oh; output_mm_w = omw; output_mm_h = omh;
    x11_monitors_reload();
    if (changed) {
        if (refresh) display_refresh_changed();   /* the screens changed under the session: tell the apps */
        for (int i = 0; i < MAX_WINDOWS; i++)
            if (windows[i].client && windows[i].configured) window_send_configure(&windows[i]);
    }
    outputs_ready = 1;
}

/* The desktop's UI scale from the X resource Xft.dpi (a HiDPI session sets it, typically 192 for 200 %): the X11
 * equivalent of the Wayland compositor's scale. Read at start and again when the XSettings daemon changes it. */
xcb_atom_t atom_resource_manager;
void read_ui_scale(void)
{
    xcb_get_property_cookie_t q = xcb_get_property(xc, 0, root_window, atom_resource_manager, XCB_ATOM_STRING, 0, 65536 / 4);
    xcb_get_property_reply_t *r = xcb_get_property_reply(xc, q, NULL);
    int scale = 100;
    if (getenv("APKLAYER_DEBUG_INPUT")) fprintf(stderr, "[x11-shell] RESOURCE_MANAGER: %d bytes, type %u\n",
        r ? xcb_get_property_value_length(r) : -1, r ? r->type : 0);
    if (r && xcb_get_property_value_length(r) > 0) {
        char *text = strndup(xcb_get_property_value(r), (size_t)xcb_get_property_value_length(r));
        char *dpi = text ? strstr(text, "Xft.dpi:") : NULL;
        double v = dpi ? atof(dpi + 8) : 0;
        if (v >= 72) scale = (int)(v * 100 / 96 + 0.5);
        free(text);
    }
    free(r);
    if (scale < 100) scale = 100;
    if (scale > 400) scale = 400;
    if (scale == output_scale) return;
    output_scale = scale;
    fprintf(stderr, "[x11-shell] UI scale %d%% (Xft.dpi)\n", scale);
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].client && windows[i].configured) window_send_configure(&windows[i]);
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
        } else if (w && window_monitor_index(w) != w->out_idx) {
            window_send_configure(w);   /* moved to another monitor: its output size/density */
        }
        if (w) keymap_overlay_follow(w);   /* the editor's overlay sits over the window's content */
    } else if (type == XCB_EXPOSE) {
        if (dragicon_event(ev)) return;
        keymap_overlay_event(ev);
        /* the last of an Expose series: the window's content was lost (first map, a WM
         * reparent/resize) - the shm frame the app sent once is shown again */
        xcb_expose_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->window);
        if (w && e->count == 0) window_expose(w);
    } else if (type == XCB_CLIENT_MESSAGE) {
        if (dnd_event(ev)) return;
        xcb_client_message_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->window);
        if (debug_input) fprintf(stderr, "[x11-shell] client message on %u: type %u data0 %u (wm_protocols %u wm_delete %u), window %s\n",
                                 e->window, e->type, e->data.data32[0], atom_wm_protocols, atom_wm_delete, w ? "found" : "unknown");
        /* a close request is WM_PROTOCOLS with WM_DELETE_WINDOW as its first word (the
         * message's type is not WM_DELETE_WINDOW itself). A window with an app attached is
         * closed as well: the app (the proxy) is what MSG_CLOSE goes to - the same close
         * the Wayland shell's xdg_toplevel handler does (bridge/shell/geometry.c). */
        if (w && e->type == atom_wm_protocols && (xcb_atom_t)e->data.data32[0] == atom_wm_delete) window_close(w);
    } else if (type == XCB_DESTROY_NOTIFY) {
        /* the window was destroyed from outside (the app died, a tool killed it): the app
         * still believes it has one, so tell it to end rather than leave it windowless */
        xcb_destroy_notify_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->window);
        if (w) { w->xwin = 0; window_close(w); }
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
    } else if (type == XCB_PROPERTY_NOTIFY) {
        xcb_property_notify_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->window);
        if (w && (e->atom == atom_net_wm_state || e->atom == atom_wm_state)) window_check_wm_state(w);
        else if (e->window == root_window && e->atom == atom_resource_manager) read_ui_scale();   /* the XSettings daemon changed Xft.dpi */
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
    { uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE; xcb_change_window_attributes(xc, root_window, XCB_CW_EVENT_MASK, &mask); }  /* Xft.dpi changes */
    intern_atoms();
    init_extensions();
    if (have_randr) xcb_randr_select_input(xc, root_window, XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE);   /* a mode/display change re-reads the screen */
    read_refresh();
    read_ui_scale();
    if (query_display) {
        int mw = output_mm_w, mh = output_mm_h, ow = output_w, oh = output_h;
        const char *sim = getenv("APKLAYER_OUTPUT_MM");
        if (sim && sscanf(sim, "%dx%d", &mw, &mh) != 2) { mw = output_mm_w; mh = output_mm_h; }
        sim = getenv("APKLAYER_OUTPUT_PX");
        if (sim && sscanf(sim, "%dx%d", &ow, &oh) != 2) { ow = output_w; oh = output_h; }
        printf("density %d\nmobile %d\noutput %dx%d px %dx%d mm scale %d%%\n",
               x11_display_density(), x11_display_mobile(), ow, oh, mw, mh, output_scale);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--compositor-gpu")) {
        /* No dmabuf feedback on X11: the GPU behind the server is not queryable through the protocol, so report the
         * first DRM render node the desktop exposes (cli/gpus.cpp resolves the path through /sys/class/drm). */
        for (int minor = 128; minor < 256; minor++) {
            char path[32];
            snprintf(path, sizeof path, "/dev/dri/renderD%d", minor);
            if (access(path, F_OK) == 0) { printf("%s\n", path); return 0; }
        }
        return 0;
    }

    input_init();
    xi2_init();
    cursor_init();
    clipboard_init();
    dnd_init();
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
        struct pollfd pfd[2 + CLIPBOARD_FDS + IME_FDS + GAMEPAD_FDS + MAX_CLIENTS];
        struct client *who[2 + CLIPBOARD_FDS + IME_FDS + GAMEPAD_FDS + MAX_CLIENTS];
        int n = 0;
        xcb_flush(xc);
        pfd[n++] = (struct pollfd){ .fd = xfd, .events = POLLIN };
        pfd[n++] = (struct pollfd){ .fd = lfd, .events = POLLIN };
        clipboard_pollfds(pfd + n); n += CLIPBOARD_FDS;
        int ime_timeout = ime_pollfds(pfd + n); n += IME_FDS;
        gamepad_pollfds(pfd + n);  n += GAMEPAD_FDS;
        int sfd = sharpen_win_fd();  /* the render filter's epoll set (fences, the render thread's eventfd) */
        if (sfd >= 0) pfd[n++] = (struct pollfd){ .fd = sfd, .events = POLLIN };
        int cbase = n;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd < 0) continue;
            who[n] = &clients[i];
            pfd[n++] = (struct pollfd){ .fd = clients[i].fd, .events = (short)(POLLIN | (clients[i].pend_len ? POLLOUT : 0)) };
        }
        int timeout = vsync_timeout();
        { int mt = pointer_motion_timeout(); if (mt >= 0 && (timeout < 0 || mt < timeout)) timeout = mt; }
        { int kt = keymap_timeout(); if (kt >= 0 && (timeout < 0 || kt < timeout)) timeout = kt; }   /* timed fingers of the key mapping */
        { int st = sharpen_win_timeout(); if (st >= 0 && (timeout < 0 || st < timeout)) timeout = st; }  /* the render filter's helper */
        for (int i = 0; i < MAX_WINDOWS; i++) if (windows[i].client) {  /* frame generation's next wake and idle memory release */
            int ft = fgwin_timeout(&windows[i]); if (ft >= 0 && (timeout < 0 || ft < timeout)) timeout = ft;
            int fi = fgwin_idle_ms(&windows[i]); if (fi >= 0 && (timeout < 0 || fi < timeout)) timeout = fi;
        }
        if (ime_timeout >= 0 && (timeout < 0 || ime_timeout < timeout)) timeout = ime_timeout;
        framecb_timeout(&timeout);   /* frame generation's next refresh */
        display_refresh_poll();
        if (poll(pfd, (nfds_t)n, timeout) < 0 && errno != EINTR) break;

        if (pfd[0].revents & POLLIN) {
            xcb_generic_event_t *ev;
            while ((ev = xcb_poll_for_event(xc))) {
                /* the send_event bit (0x80) is set on events another client sent us - notably
                 * the WM's WM_DELETE_WINDOW ClientMessage - and must not leak into dispatch:
                 * 33|0x80 = 161 fell into the XInput2 event range and was swallowed there */
                uint8_t t = ev->response_type & 0x7f;
                if (t == 0) {
                    xcb_generic_error_t *er = (void *)ev;
                    fprintf(stderr, "[x11-shell] X error %u (opcode %u/%u, resource %u)\n",
                            er->error_code, er->major_code, er->minor_code, er->resource_id);
                    if (dri3_opcode && er->major_code == dri3_opcode) present_import_error(er->resource_id);
                } else if (t == XCB_GE_GENERIC) {
                    xcb_ge_generic_event_t *ge = (void *)ev;
                    if (ge->extension == present_opcode) {
                        xcb_present_complete_notify_event_t *pc = (void *)ev;
                        if (pc->event_type == XCB_PRESENT_EVENT_COMPLETE_NOTIFY) {
                            if (getenv("APKLAYER_DEBUG_INPUT")) fprintf(stderr, "[x11-shell] present complete serial %u of %u\n", pc->serial, pc->window);
                            vsync_complete(pc->serial, pc->ust);
                        }
                    } else if (xi2_opcode && ge->extension == xi2_opcode) {
                        xi2_events(ev, ge->event_type);   /* touch, pen, captured mouse (xi2.c) */
                    }
                } else if (have_shm && shm_base && t == shm_base + XCB_SHM_COMPLETION) {
                    shm_complete(((xcb_shm_completion_event_t *)ev)->shmseg);
                } else if (kb_event(t, ev)) {
                    /* XKB state or keymap changed (keyboard.c) */
                } else if (have_randr && randr_base && t == randr_base + XCB_RANDR_SCREEN_CHANGE_NOTIFY) {
                    read_refresh();
                } else if ((t & 0x7f) == XCB_PROPERTY_NOTIFY) {
                    clipboard_events(ev);   /* the selection transfer's property on its window */
                    dnd_event(ev);
                    window_event(ev);       /* Xft.dpi on the root, a window's state (minimized) */
                } else if ((t & 0x7f) == XCB_SELECTION_NOTIFY || (t & 0x7f) == XCB_SELECTION_CLEAR
                           || (t & 0x7f) == XCB_SELECTION_REQUEST) {
                    clipboard_events(ev);
                    dnd_event(ev);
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
            if (c && cfd >= 0) { memset(c, 0, sizeof *c); c->fd = cfd; c->foreign = appinfo_peer_foreign(cfd); }
            else if (cfd >= 0) close(cfd);
        }
        clipboard_dispatch(pfd + 2);
        ime_dispatch(pfd + 2 + CLIPBOARD_FDS);
        gamepad_dispatch(pfd + 2 + CLIPBOARD_FDS + IME_FDS);
        keymap_tick();
        pointer_motion_due();
        sharpen_win_poll();   /* the filter's helper thread and fences */
        framecb_fire();       /* frame generation's refresh callbacks */
        vsync_due();
        for (int i = cbase; i < n; i++) {
            if (who[i]->fd >= 0 && (pfd[i].revents & POLLOUT)) client_flush(who[i]);
            if (who[i]->fd >= 0 && (pfd[i].revents & (POLLIN | POLLHUP | POLLERR))) client_read(who[i]);
        }
    }
    fprintf(stderr, "[x11-shell] X11 connection lost\n");
    return 1;
}
