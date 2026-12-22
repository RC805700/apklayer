/* Drag and drop from the desktop into an app window: the XDND protocol (freedesktop),
 * beside the Wayland shell's wl_data_device drops, both delivering MSG_DROP. The app's X
 * windows carry XdndAware (version 5). A drag over a window is accepted (XndStatus) when it
 * offers something the app can take - copied files (text/uri-list), an image, HTML or text
 * - and a drop reads the chosen target from XdndSelection (INCR for large data), copies the
 * files into a files-in-* directory of the clip directory and sends MSG_DROP {id, x, y} with
 * the rich body (clipboard_in.c clipin_send_drop). Only COPY is accepted. */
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
    int dropping;
    xcb_window_t drop_src;
    struct window *drop_target;
    int drop_x, drop_y, drop_version;
    int incr;
    uint8_t *buf;
    size_t len, cap;
};
static struct dnd_state d;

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

static void send_status(xcb_window_t target, xcb_window_t src, int accept)
{
    xcb_client_message_event_t ev = { 0 };
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = src;
    ev.type = a_status;
    ev.data.data32[0] = target;
    ev.data.data32[1] = accept ? 3 : 0;   /* bit0: accepts the drop; bit1: wants position updates */
    ev.data.data32[2] = 0;
    ev.data.data32[3] = 0;
    ev.data.data32[4] = accept ? a_copy : XCB_ATOM_NONE;
    xcb_send_event(xc, 0, src, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
    xcb_flush(xc);
}

static void send_finished(xcb_window_t src, struct window *target, int version, int ok)
{
    if (version < 5 || !target) return;
    xcb_client_message_event_t ev = { 0 };
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = src;
    ev.type = a_finished;
    ev.data.data32[0] = target->xwin;
    ev.data.data32[1] = ok ? 1 : 0;
    ev.data.data32[2] = ok ? a_copy : XCB_ATOM_NONE;
    xcb_send_event(xc, 0, src, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
    xcb_flush(xc);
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

/* The XDND event (ClientMessage, SelectionNotify or PropertyNotify) for this shell; 1 when it was ours. */
int dnd_event(xcb_generic_event_t *ev)
{
    uint8_t type = ev->response_type & 0x7f;
    if (type == XCB_CLIENT_MESSAGE) {
        xcb_client_message_event_t *e = (void *)ev;
        if (e->type == a_enter) {
            struct window *w = window_for_window(e->window);
            if (!w) return 0;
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
            return 1;
        }
        if (e->type == a_drop) {
            if (!d.active || e->data.data32[0] != d.src) return 1;
            struct window *w = window_for_window(e->window);
            int ok = w && d.want && w == d.target;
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
            if (d.active && e->data.data32[0] == d.src) d.active = 0;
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
