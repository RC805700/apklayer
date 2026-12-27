/* Drag and drop across the X11 desktop: the XDND protocol (freedesktop), both directions.
 *
 * Desktop -> app (the destination): the app's X windows carry XdndAware (version 5). A drag
 * over a window is accepted (XdndStatus) when it offers something the app can take - copied
 * files (text/uri-list), an image, HTML or text - and hover positions go to the app as
 * MSG_DRAG {id, over, x, y px} + MIME type while it is over the window. A drop reads the
 * chosen target from XdndSelection (INCR for large data), copies files into a files-in-*
 * directory of the clip directory and sends MSG_DROP {id, x, y} with the rich body
 * (clipboard_in.c clipin_send_drop). Only COPY is accepted.
 *
 * App -> desktop (the source): MSG_DRAG_OUT (clipboard.c) starts an XDND drag from the app
 * window the held pointer went down on. The shell owns XdndSelection with the app's body,
 * finds the XdndAware window under the pointer (querying through the pointer's child stack),
 * sends Enter/Position, follows XdndStatus, sends Drop on release and answers the target's
 * SelectionRequest from clipboard.c (clipboard_set_drag_offer), until XdndFinished. */
#include "x11shell.h"

static xcb_atom_t a_aware, a_enter, a_position, a_status, a_drop, a_finished, a_leave, a_selection, a_copy, a_type_list;
static xcb_atom_t a_uri, a_html, a_png, a_utf8, a_string, a_text_utf8, a_text_plain, a_incr;
static xcb_window_t dnd_win;
static xcb_atom_t dnd_prop;

struct dnd_state {
    int active;
    xcb_window_t src;
    struct window *target;
    int version;
    xcb_atom_t chosen;
    int kind;
    int want;
    int x, y;                 /* target window physical pixels */
    /* hover feedback (MSG_DRAG) to the app window whose pointer area the drag is over */
    struct window *hover_w;
    int hover_x, hover_y, hover_over;
    const char *hover_mime;
    /* a drop being read from the source */
    int dropping;
    xcb_window_t drop_src;
    struct window *drop_target;
    int drop_x, drop_y, drop_version;
    int incr;
    uint8_t *buf;
    size_t len, cap;
};
static struct dnd_state d;

/* This shell's own XDND drag out of an app (MSG_DRAG_OUT). */
struct dnd_source_state {
    int active;               /* pointer still held: motion/release are the shell's */
    int wait_finished;        /* Drop sent; the offer stays until XdndFinished */
    struct client *client;
    struct window *origin;
    struct clip_offer *offer; /* owned; registered with clipboard.c as its drag offer */
    xcb_window_t target;
    int target_version;
    xcb_window_t finish_target;
    int status_seen, accepted, want_pos;
    int root_x, root_y;
};
static struct dnd_source_state dnd_src;

static xcb_atom_t dins(const char *name)
{
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(xc, xcb_intern_atom(xc, 0, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t a = r ? r->atom : XCB_ATOM_STRING;
    free(r);
    return a;
}

void dnd_init(void)
{
    a_aware = dins("XdndAware");
    a_enter = dins("XdndEnter");
    a_position = dins("XdndPosition");
    a_status = dins("XdndStatus");
    a_drop = dins("XdndDrop");
    a_finished = dins("XdndFinished");
    a_leave = dins("XdndLeave");
    a_selection = dins("XdndSelection");
    a_copy = dins("XdndActionCopy");
    a_type_list = dins("XdndTypeList");
    a_uri = dins("text/uri-list");
    a_html = dins("text/html");
    a_png = dins("image/png");
    a_utf8 = dins("UTF8_STRING");
    a_string = dins("STRING");
    a_text_utf8 = dins("text/plain;charset=utf-8");
    a_text_plain = dins("text/plain");
    a_incr = dins("INCR");
    dnd_prop = dins("APKLAYER_DND");
    dnd_win = xcb_generate_id(xc);
    uint32_t events = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(xc, 0, dnd_win, root_window, -1, -1, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &events);
    xcb_flush(xc);
}

/* The window tells drag sources it takes drops, XDND version 5. */
void dnd_init_window(xcb_window_t xwin)
{
    uint32_t version = 5;
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, xwin, a_aware, XCB_ATOM_ATOM, 32, 1, &version);
}

/* A ClientMessage to a window without selecting it (XSendEvent with NoEventMask). */
static void send_cm(xcb_window_t dest, xcb_atom_t type, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3, uint32_t d4)
{
    xcb_client_message_event_t ev = { 0 };
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = dest;
    ev.type = type;
    ev.data.data32[0] = d0;
    ev.data.data32[1] = d1;
    ev.data.data32[2] = d2;
    ev.data.data32[3] = d3;
    ev.data.data32[4] = d4;
    xcb_send_event(xc, 0, dest, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
    xcb_flush(xc);
}

/* ---- destination: hover feedback (MSG_DRAG) ---- */

static const char *hover_mime_name(int kind)
{
    switch (kind) {
    case K_URIS: return "text/uri-list";
    case K_IMAGE: return "image/png";
    case K_HTML: return "text/html";
    default: return "text/plain;charset=utf-8";
    }
}

static void hover_send(int over)
{
    if ((!over && !d.hover_over) || !d.hover_w || !d.hover_w->client) return;
    d.hover_over = over;
    char body[16 + 128];
    int32_t head[4] = { W_ID(d.hover_w), over, d.hover_x, d.hover_y };
    size_t n = strnlen(d.hover_mime ? d.hover_mime : "", sizeof body - 16);
    memcpy(body, head, 16);
    if (n) memcpy(body + 16, d.hover_mime, n);
    send_bytes(W_TARGET(d.hover_w), MSG_DRAG, body, 16 + n);
}

static void hover_end(void)
{
    if (d.hover_w) hover_send(0);
    d.hover_w = NULL;
    d.hover_over = 0;
    d.hover_mime = NULL;
}

/* Where the drag is over the window (window physical pixels) -> MSG_DRAG in the app's pixels. */
static void hover_over(struct window *w, int wx, int wy)
{
    if (!d.want || !w || !w->client) return;
    int lx, ly, ax, ay;
    window_input_logical(w, wx, wy, &lx, &ly);
    window_to_app(w, &lx, &ly);
    ax = window_px(w, lx);
    ay = window_px(w, ly);
    if (d.hover_w == w && d.hover_over && d.hover_x == ax && d.hover_y == ay) return;
    if (d.hover_w && d.hover_w != w) hover_end();
    d.hover_w = w;
    d.hover_x = ax;
    d.hover_y = ay;
    d.hover_mime = hover_mime_name(d.kind);
    d.hover_over = 1;
    hover_send(1);
}

/* ---- destination: status, drop, transfer ---- */

static void send_status(xcb_window_t target, xcb_window_t src, int accept)
{
    send_cm(src, a_status, target, accept ? 3 : 0, 0, 0, accept ? a_copy : XCB_ATOM_NONE);   /* bit0: accepts; bit1: wants positions */
}

static void send_finished(xcb_window_t src, struct window *target, int version, int ok)
{
    if (version < 5 || !target) return;
    send_cm(src, a_finished, target->xwin, ok ? 1 : 0, ok ? a_copy : XCB_ATOM_NONE, 0, 0);
}

static void drop_reset(void)
{
    free(d.buf);
    d.buf = NULL; d.len = d.cap = 0;
    d.dropping = 0; d.incr = 0;
}

static void drop_done(int ok)
{
    if (!d.dropping) return;
    if (ok && d.drop_target && d.buf && d.len) {
        struct client *c = W_TARGET(d.drop_target);
        if (c && c->fd >= 0) {
            int lx, ly, ax, ay;
            window_input_logical(d.drop_target, d.drop_x, d.drop_y, &lx, &ly);
            window_to_app(d.drop_target, &lx, &ly);
            ax = window_px(d.drop_target, lx); ay = window_px(d.drop_target, ly);
            clipin_send_drop(c, d.kind, W_ID(d.drop_target), ax, ay, d.buf, d.len, d.kind == K_IMAGE ? "image/png" : "");
        }
    }
    send_finished(d.drop_src, d.drop_target, d.drop_version, ok);
    drop_reset();
}

static void drop_data(const uint8_t *data, size_t n, int final)
{
    if (!d.dropping) return;
    const size_t cap = 16u << 20;
    if (n && d.len < cap) {
        size_t take = n > cap - d.len ? cap - d.len : n;
        if (d.len + take > d.cap) {
            size_t nc = d.cap ? d.cap : 4096;
            while (nc < d.len + take) nc *= 2;
            uint8_t *b = realloc(d.buf, nc);
            if (!b) { d.incr = 0; drop_done(0); return; }
            d.buf = b; d.cap = nc;
        }
        memcpy(d.buf + d.len, data, take);
        d.len += take;
    }
    if (final) drop_done(d.len > 0);
}

static void drop_read_property(int initial)
{
    xcb_get_property_reply_t *r = xcb_get_property_reply(xc, xcb_get_property(xc, 1, dnd_win, dnd_prop, XCB_ATOM_ANY, 0, 0x1fffffff / 4), NULL);
    if (!r) { if (initial) drop_done(0); return; }
    int n = xcb_get_property_value_length(r);
    if (initial && r->type == a_incr) { d.incr = 1; free(r); return; }
    if (!r->type || r->type == XCB_ATOM_NONE) { free(r); if (initial) drop_done(0); return; }
    if (d.incr) {
        if (n == 0) { free(r); drop_done(d.len > 0); return; }
        drop_data(xcb_get_property_value(r), (size_t)n, 0);
    } else {
        drop_data(xcb_get_property_value(r), (size_t)n, 1);
    }
    free(r);
}

/* ---- source: app drag (MSG_DRAG_OUT) to a desktop XDND target ---- */

static int aware_version(xcb_window_t w, int *ver)
{
    xcb_get_property_reply_t *r = xcb_get_property_reply(xc, xcb_get_property(xc, 0, w, a_aware, XCB_ATOM_ATOM, 0, 1), NULL);
    int ok = 0;
    if (r) {
        if (r->format == 32 && xcb_get_property_value_length(r) >= 4) {
            uint32_t v = 0;
            memcpy(&v, xcb_get_property_value(r), 4);
            if (v >= 3) { *ver = v > 5 ? 5 : (int)v; ok = 1; }
        }
        free(r);
    }
    return ok;
}

/* The XdndAware window under the pointer: descend from the root child to the deepest child,
 * remembering the deepest window that has XdndAware (an aware toplevel with subwindows). */
static xcb_window_t pointer_target(int *rx, int *ry, int *ver)
{
    xcb_query_pointer_reply_t *q = xcb_query_pointer_reply(xc, xcb_query_pointer(xc, root_window), NULL);
    if (!q) return 0;
    if (rx) *rx = q->root_x;
    if (ry) *ry = q->root_y;
    xcb_window_t cur = q->child, aware = 0;
    int av = 0;
    free(q);
    for (int depth = 0; cur && depth < 64; depth++) {
        int v = 0;
        if (aware_version(cur, &v)) { aware = cur; av = v; }
        xcb_query_pointer_reply_t *qr = xcb_query_pointer_reply(xc, xcb_query_pointer(xc, cur), NULL);
        if (!qr) break;
        xcb_window_t child = qr->child;
        free(qr);
        if (!child || child == cur) break;
        cur = child;
    }
    if (aware && ver) *ver = av;
    return aware;
}

static void source_clear_target(int send_leave)
{
    if (dnd_src.target) {
        if (send_leave) send_cm(dnd_src.target, a_leave, dnd_win, 0, 0, 0, 0);
        dnd_src.target = 0;
        dnd_src.target_version = 0;
    }
    dnd_src.status_seen = dnd_src.accepted = 0;
    dnd_src.want_pos = 1;
}

static void source_send_enter(xcb_window_t target, int version)
{
    struct clip_offer *o = dnd_src.offer;
    if (!o) return;
    xcb_atom_t types[12];
    int nt = 0;
    if (o->uris.len) types[nt++] = a_uri;
    if (o->image.len) types[nt++] = o->image_atom ? o->image_atom : a_png;
    if (o->html.len) types[nt++] = a_html;
    if (o->text.len) {
        types[nt++] = a_text_utf8;
        types[nt++] = a_text_plain;
        types[nt++] = a_utf8;
        types[nt++] = a_string;
    }
    if (nt > 3) xcb_change_property(xc, XCB_PROP_MODE_REPLACE, dnd_win, a_type_list, XCB_ATOM_ATOM, 32, (uint32_t)nt, types);
    else xcb_delete_property(xc, dnd_win, a_type_list);
    send_cm(target, a_enter, dnd_win, ((uint32_t)version << 24) | (nt > 3 ? 1u : 0u),
            nt > 0 ? types[0] : 0, nt > 1 ? types[1] : 0, nt > 2 ? types[2] : 0);
}

static void source_send_position(void)
{
    if (!dnd_src.target) return;
    uint32_t x = (uint32_t)(dnd_src.root_x & 0xffff), y = (uint32_t)(dnd_src.root_y & 0xffff);
    send_cm(dnd_src.target, a_position, dnd_win, 0, (x << 16) | y, XCB_CURRENT_TIME, a_copy);
}

static void source_enter_target(xcb_window_t target, int version)
{
    dnd_src.target = target;
    dnd_src.target_version = version;
    dnd_src.status_seen = dnd_src.accepted = 0;
    dnd_src.want_pos = 1;
    source_send_enter(target, version);
    source_send_position();
}

static void source_cleanup(int send_leave)
{
    if (dnd_src.target && send_leave) send_cm(dnd_src.target, a_leave, dnd_win, 0, 0, 0, 0);
    dnd_src.target = 0;
    dnd_src.target_version = 0;
    dnd_src.status_seen = dnd_src.accepted = 0;
    dnd_src.want_pos = 1;
    dnd_src.active = 0;
    dnd_src.wait_finished = 0;
    dnd_src.finish_target = 0;
    if (dnd_src.offer) {
        clipboard_clear_drag_offer(dnd_src.offer);
        clip_offer_clear(dnd_src.offer);
        free(dnd_src.offer);
        dnd_src.offer = NULL;
    }
    dnd_src.client = NULL;
    dnd_src.origin = NULL;
    dragicon_done();
    xcb_flush(xc);
}

int dnd_source_active(void) { return dnd_src.active; }

int dnd_source_start(struct client *c, struct window *origin, struct clip_offer *offer)
{
    if (!c || !origin || !offer || !dnd_win) return 0;
    source_cleanup(1);
    dnd_src.client = c;
    dnd_src.origin = origin;
    dnd_src.offer = offer;
    dnd_src.active = 1;
    dnd_src.wait_finished = 0;
    dnd_src.target = 0;
    dnd_src.target_version = 0;
    dnd_src.finish_target = 0;
    dnd_src.status_seen = dnd_src.accepted = 0;
    dnd_src.want_pos = 1;
    clipboard_set_drag_offer(offer);
    xcb_set_selection_owner(xc, dnd_win, a_selection, XCB_CURRENT_TIME);
    dragicon_show(window_scale(origin));
    int rx = 0, ry = 0, ver = 0;
    xcb_window_t t = pointer_target(&rx, &ry, &ver);
    dnd_src.root_x = rx;
    dnd_src.root_y = ry;
    dragicon_move(rx, ry);
    if (t) source_enter_target(t, ver);
    xcb_flush(xc);
    if (debug_input) fprintf(stderr, "[x11-shell] drag from app (%zu bytes text, html %zu, image %zu, uris %zu)\n",
                             offer->text.len, offer->html.len, offer->image.len, offer->uris.len);
    return 1;
}

void dnd_source_motion(int root_x, int root_y)
{
    if (!dnd_src.active) return;
    int rx = root_x, ry = root_y, ver = 0;
    xcb_window_t t = pointer_target(&rx, &ry, &ver);
    dnd_src.root_x = rx;
    dnd_src.root_y = ry;
    dragicon_move(rx, ry);
    if (t != dnd_src.target) {
        source_clear_target(1);
        if (t) source_enter_target(t, ver);
    } else if (t && (!dnd_src.status_seen || dnd_src.want_pos)) {
        source_send_position();
    }
    xcb_flush(xc);
}

void dnd_source_release(int root_x, int root_y)
{
    if (!dnd_src.active) return;
    int rx = root_x, ry = root_y, ver = 0;
    xcb_window_t t = pointer_target(&rx, &ry, &ver);
    dnd_src.root_x = rx;
    dnd_src.root_y = ry;
    dragicon_move(rx, ry);
    if (t != dnd_src.target) {
        source_clear_target(1);
        if (t) source_enter_target(t, ver);
    }
    dnd_src.active = 0;
    if (dnd_src.target && dnd_src.target_version >= 3 && dnd_src.accepted) {
        xcb_window_t target = dnd_src.target;
        dnd_src.finish_target = target;
        dnd_src.wait_finished = 1;
        dnd_src.target = 0;
        dnd_src.target_version = 0;
        dnd_src.status_seen = dnd_src.accepted = 0;
        dnd_src.want_pos = 1;
        send_cm(target, a_drop, dnd_win, 0, XCB_CURRENT_TIME, 0, 0);
        dragicon_done();
        if (debug_input) fprintf(stderr, "[x11-shell] drag from app dropped\n");
    } else {
        if (debug_input) fprintf(stderr, "[x11-shell] drag from app cancelled\n");
        source_cleanup(1);
    }
    xcb_flush(xc);
}

void dnd_source_client_drop(struct client *c)
{
    if (dnd_src.client == c && (dnd_src.active || dnd_src.wait_finished || dnd_src.offer)) source_cleanup(1);
}

void dnd_source_window_gone(struct window *w)
{
    if (dnd_src.origin == w) {
        dnd_src.origin = NULL;
        if (dnd_src.active) source_cleanup(1);
    }
}

static void source_finished(int ok)
{
    if (!dnd_src.wait_finished) return;
    dnd_src.wait_finished = 0;
    dnd_src.finish_target = 0;
    if (debug_input) fprintf(stderr, "[x11-shell] drag from app finished (%s)\n", ok ? "accepted" : "refused");
    if (dnd_src.offer) {
        clipboard_clear_drag_offer(dnd_src.offer);
        clip_offer_clear(dnd_src.offer);
        free(dnd_src.offer);
        dnd_src.offer = NULL;
    }
    dnd_src.client = NULL;
    dnd_src.origin = NULL;
    dragicon_done();
    xcb_flush(xc);
}

/* ---- events ---- */

/* The XDND event (ClientMessage, SelectionNotify or PropertyNotify) for this shell; 1 when it was ours. */
int dnd_event(xcb_generic_event_t *ev)
{
    uint8_t type = ev->response_type & 0x7f;
    if (type == XCB_CLIENT_MESSAGE) {
        xcb_client_message_event_t *e = (void *)ev;
        /* our own drag source's replies from the target */
        if (e->type == a_status && e->window == dnd_win) {
            if (!dnd_src.active || !dnd_src.target || e->data.data32[0] != dnd_src.target) return 1;
            dnd_src.status_seen = 1;
            dnd_src.accepted = (e->data.data32[1] & 1) && e->data.data32[4] == a_copy;
            dnd_src.want_pos = (e->data.data32[1] & 2) != 0;
            if (debug_input) fprintf(stderr, "[x11-shell] xdnd status from %u: %s%s\n", dnd_src.target,
                                     dnd_src.accepted ? "accept" : "refuse", dnd_src.want_pos ? ", positions" : "");
            return 1;
        }
        if (e->type == a_finished && e->window == dnd_win) {
            if (dnd_src.wait_finished && e->data.data32[0] == dnd_src.finish_target) source_finished((int)(e->data.data32[1] & 1));
            return 1;
        }
        if (e->type == a_enter) {
            struct window *w = window_for_window(e->window);
            if (!w) return 0;
            hover_end();
            drop_reset();
            d.active = 1; d.src = e->data.data32[0]; d.target = w;
            d.version = (int)((e->data.data32[1] >> 24) & 0xff);
            d.x = d.y = 0; d.chosen = 0; d.kind = -1; d.want = 0;
            xcb_atom_t types[32];
            int nt = 0;
            if (e->data.data32[1] & 1) {
                xcb_get_property_reply_t *r = xcb_get_property_reply(xc,
                    xcb_get_property(xc, 0, d.src, a_type_list, XCB_ATOM_ATOM, 0, 32), NULL);
                if (r) {
                    int n = xcb_get_property_value_length(r) / 4;
                    const xcb_atom_t *ta = xcb_get_property_value(r);
                    if (r->type == XCB_ATOM_ATOM) for (int i = 0; i < n && nt < 32; i++) types[nt++] = ta[i];
                    free(r);
                }
            } else {
                for (int i = 2; i < 5; i++) if (e->data.data32[i]) types[nt++] = e->data.data32[i];
            }
            /* preference: copied files, image, HTML, text */
            for (int i = 0; i < nt; i++) if (types[i] == a_uri) { d.chosen = a_uri; d.kind = K_URIS; break; }
            if (!d.chosen) for (int i = 0; i < nt; i++) if (types[i] == a_png) { d.chosen = a_png; d.kind = K_IMAGE; break; }
            if (!d.chosen) for (int i = 0; i < nt; i++) if (types[i] == a_html) { d.chosen = a_html; d.kind = K_HTML; break; }
            if (!d.chosen) {
                for (int i = 0; i < nt; i++)
                    if (types[i] == a_utf8 || types[i] == a_text_utf8 || types[i] == a_string || types[i] == a_text_plain) {
                        d.chosen = types[i]; d.kind = K_TEXT; break;
                    }
            }
            d.want = d.chosen != 0;
            if (debug_input) fprintf(stderr, "[x11-shell] xdnd enter from %u on '%s': %d type(s), %s\n", d.src, w->title, nt, d.want ? "accept" : "refuse");
            return 1;
        }
        if (e->type == a_position) {
            if (!d.active || e->data.data32[0] != d.src) return 1;
            int root_x = (int)((e->data.data32[2] >> 16) & 0xffff), root_y = (int)(e->data.data32[2] & 0xffff);
            xcb_translate_coordinates_reply_t *t = xcb_translate_coordinates_reply(xc,
                xcb_translate_coordinates(xc, root_window, e->window, (int16_t)root_x, (int16_t)root_y), NULL);
            if (t) { d.x = t->dst_x; d.y = t->dst_y; free(t); } else { d.x = root_x; d.y = root_y; }
            send_status(e->window, d.src, d.want);
            if (d.want && window_for_window(e->window) == d.target) hover_over(d.target, d.x, d.y);
            return 1;
        }
        if (e->type == a_drop) {
            if (!d.active || e->data.data32[0] != d.src) return 1;
            struct window *w = window_for_window(e->window);
            int ok = w && d.want && w == d.target;
            hover_end();
            if (ok) {
                drop_reset();
                d.dropping = 1; d.incr = 0;
                d.drop_src = d.src; d.drop_target = w; d.drop_version = d.version;
                d.drop_x = d.x; d.drop_y = d.y;
                xcb_convert_selection(xc, dnd_win, a_selection, d.chosen, dnd_prop, (xcb_timestamp_t)e->data.data32[2]);
                xcb_flush(xc);
            } else send_finished(d.src, w, d.version, 0);
            d.active = 0;
            return 1;
        }
        if (e->type == a_leave) {
            if (d.active && e->data.data32[0] == d.src) {
                hover_end();
                d.active = 0;
            }
            return 1;
        }
        return 0;
    }
    if (type == XCB_SELECTION_NOTIFY) {
        xcb_selection_notify_event_t *e = (void *)ev;
        if (!d.dropping || e->requestor != dnd_win) return 0;
        if (e->property == XCB_ATOM_NONE || e->property != dnd_prop) { drop_done(0); return 1; }
        drop_read_property(1);
        return 1;
    }
    if (type == XCB_PROPERTY_NOTIFY) {
        xcb_property_notify_event_t *e = (void *)ev;
        if (!d.dropping || !d.incr || e->window != dnd_win || e->atom != dnd_prop || e->state != XCB_PROPERTY_NEW_VALUE) return 0;
        drop_read_property(0);
        return 1;
    }
    return 0;
}
