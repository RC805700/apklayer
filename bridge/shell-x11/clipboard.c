/* ICCCM CLIPBOARD/PRIMARY selection. Rich clips (HTML/image/files) are reduced to
 * their text in this first X11 backend; the app-side message format is unchanged. */
#include "x11shell.h"

static char *owned;
static size_t owned_len;
static xcb_atom_t xfer_prop;
static xcb_window_t requestor_win;

static void own_selection(void)
{
    xcb_set_selection_owner(xc, root_window, atom_clipboard, XCB_CURRENT_TIME);
    xcb_set_selection_owner(xc, root_window, atom_primary, XCB_CURRENT_TIME);
    xcb_flush(xc);
}

void clipboard_init(void)
{
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(xc,
        xcb_intern_atom(xc, 0, 13, "APKLAYER_XFER"), NULL);
    xfer_prop = r ? r->atom : XCB_ATOM_STRING;
    free(r);
    requestor_win = xcb_generate_id(xc);
    xcb_create_window(xc, 0, requestor_win, root_window, -1, -1, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0, NULL);
}

static void send_text(struct client *c, const char *text, size_t len)
{
    if (!c || c->fd < 0 || !text || !len) return;
    if (len > 60000) len = 60000;
    if (c->last_clipboard && c->last_clipboard_len == len && !memcmp(c->last_clipboard, text, len)) return;
    send_bytes(c, MSG_CLIPBOARD, text, len);
    free(c->last_clipboard);
    c->last_clipboard = malloc(len);
    if (c->last_clipboard) { memcpy(c->last_clipboard, text, len); c->last_clipboard_len = len; }
    else c->last_clipboard_len = 0;
}

void clipboard_push_to(struct window *w)
{
    struct client *c = w ? W_TARGET(w) : NULL;
    if (!c) return;
    if (owned && owned_len) send_text(c, owned, owned_len);
    else {
        /* ask the current X selection owner for its text; SelectionNotify completes it */
        xcb_convert_selection(xc, requestor_win, atom_clipboard, atom_utf8, xfer_prop, XCB_CURRENT_TIME);
        xcb_flush(xc);
    }
}

void clipboard_set(struct client *c, const char *text, size_t len)
{
    (void)c;
    free(owned);
    owned = len ? malloc(len) : NULL;
    owned_len = 0;
    if (owned) { memcpy(owned, text, len); owned_len = len; }
    own_selection();
}

void clipboard_set_rich(struct client *c, const uint8_t *p, size_t len)
{
    if (len < 4) return;
    uint32_t tlen = 0;
    memcpy(&tlen, p, 4);
    if (tlen > len - 4) tlen = (uint32_t)(len - 4);
    clipboard_set(c, (const char *)p + 4, tlen);
}

void clipboard_client_drop(struct client *c)
{
    if (c && c->last_clipboard) { free(c->last_clipboard); c->last_clipboard = NULL; c->last_clipboard_len = 0; }
}

static void provide(xcb_selection_request_event_t *e, const char *data, size_t len)
{
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, e->requestor, e->property,
                        e->target == atom_string ? XCB_ATOM_STRING : atom_utf8, 8, len, data);
    xcb_selection_notify_event_t n = { 0 };
    n.response_type = XCB_SELECTION_NOTIFY;
    n.requestor = e->requestor;
    n.selection = e->selection;
    n.target = e->target;
    n.property = e->property;
    xcb_send_event(xc, 0, e->requestor, XCB_EVENT_MASK_PROPERTY_CHANGE, (const char *)&n);
    xcb_flush(xc);
}

void clipboard_events(xcb_generic_event_t *ev)
{
    uint8_t t = ev->response_type & 0x7f;
    if (t == XCB_SELECTION_REQUEST) {
        xcb_selection_request_event_t *e = (void *)ev;
        if ((e->selection == atom_clipboard || e->selection == atom_primary) && owned) {
            if (e->target == atom_targets) {
                xcb_atom_t a[3] = { atom_targets, atom_string, atom_utf8 };
                xcb_change_property(xc, XCB_PROP_MODE_REPLACE, e->requestor, e->property,
                                    XCB_ATOM_ATOM, 32, 3, a);
                xcb_selection_notify_event_t n = { 0 };
                n.response_type = XCB_SELECTION_NOTIFY;
                n.requestor = e->requestor; n.selection = e->selection; n.target = e->target; n.property = e->property;
                xcb_send_event(xc, 0, e->requestor, XCB_EVENT_MASK_PROPERTY_CHANGE, (const char *)&n);
                xcb_flush(xc);
            } else if (e->target == atom_string || e->target == atom_utf8 || e->target == XCB_ATOM_STRING)
                provide(e, owned, owned_len);
            else {
                xcb_selection_notify_event_t n = { 0 };
                n.response_type = XCB_SELECTION_NOTIFY;
                n.requestor = e->requestor; n.selection = e->selection; n.target = e->target; n.property = XCB_ATOM_NONE;
                xcb_send_event(xc, 0, e->requestor, XCB_EVENT_MASK_PROPERTY_CHANGE, (const char *)&n);
                xcb_flush(xc);
            }
        } else {
            xcb_selection_notify_event_t n = { 0 };
            n.response_type = XCB_SELECTION_NOTIFY;
            n.requestor = e->requestor; n.selection = e->selection; n.target = e->target; n.property = XCB_ATOM_NONE;
            xcb_send_event(xc, 0, e->requestor, XCB_EVENT_MASK_PROPERTY_CHANGE, (const char *)&n);
            xcb_flush(xc);
        }
    } else if (t == XCB_SELECTION_CLEAR) {
        xcb_selection_clear_event_t *e = (void *)ev;
        if (e->selection == atom_clipboard || e->selection == atom_primary) { free(owned); owned = NULL; owned_len = 0; }
    } else if (t == XCB_SELECTION_NOTIFY) {
        xcb_selection_notify_event_t *e = (void *)ev;
        if (e->property == xfer_prop && e->property != XCB_ATOM_NONE) {
            xcb_get_property_cookie_t q = xcb_get_property(xc, 1, requestor_win, xfer_prop,
                XCB_ATOM_ANY, 0, 60000 / 4);
            xcb_get_property_reply_t *r = xcb_get_property_reply(xc, q, NULL);
            if (r && r->type && r->value_len) {
                size_t n = xcb_get_property_value_length(r);
                char *buf = malloc(n + 1);
                if (buf) {
                    memcpy(buf, xcb_get_property_value(r), n); buf[n] = 0;
                    send_text(keyboard_focus ? W_TARGET(keyboard_focus) : NULL, buf, n);
                    free(buf);
                }
            }
            free(r);
            xcb_delete_property(xc, requestor_win, xfer_prop);
        }
    }
}

void clipboard_pollfds(struct pollfd *p)
{
    p[0].fd = -1; p[0].events = 0;
    p[1].fd = -1; p[1].events = 0;
}
void clipboard_dispatch(struct pollfd *p) { (void)p; }
