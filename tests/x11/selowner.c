#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xcb/xcb.h>

static xcb_atom_t intern(xcb_connection_t *c, const char *n) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, (uint16_t)strlen(n), n), NULL);
    xcb_atom_t a = r ? r->atom : 0; free(r); return a;
}
int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const char *disp = argv[1], *mode = argv[2], *file = argc > 3 ? argv[3] : "";
    xcb_connection_t *c = xcb_connect(disp, NULL);
    if (xcb_connection_has_error(c)) return 1;
    xcb_screen_t *s = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    xcb_window_t w = xcb_generate_id(c);
    xcb_create_window(c, 0, w, s->root, -10, -10, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0, NULL);
    xcb_atom_t sel = intern(c, strcmp(mode, "primary-text") == 0 ? "PRIMARY" : "CLIPBOARD");
    xcb_atom_t targets = intern(c, "TARGETS"), utf8 = intern(c, "UTF8_STRING"), string = intern(c, "STRING");
    xcb_atom_t html = intern(c, "text/html"), png = intern(c, "image/png"), uris = intern(c, "text/uri-list"), incr = intern(c, "INCR");
    xcb_set_selection_owner(c, w, sel, XCB_CURRENT_TIME);
    xcb_flush(c);
    fprintf(stderr, "owner %s on %s\n", mode, disp);
    int rich = strcmp(mode, "rich") == 0;
    const char *text = "hello rich";
    const char *html_data = "<b>hi</b>";
    const char *img_data = "\x89PNG\r\n\x1a\nfakepng";
    char uri[512] = "";
    if (file[0]) { snprintf(uri, sizeof uri, "file://%s\r\n", file); }
    for (;;) {
        xcb_generic_event_t *ev = xcb_wait_for_event(c);
        if (!ev) break;
        if ((ev->response_type & 0x7f) == XCB_SELECTION_REQUEST) {
            xcb_selection_request_event_t *q = (void *)ev;
            int ok = 1;
            if (q->target == targets) {
                xcb_atom_t list[8]; int n = 0;
                list[n++] = targets; list[n++] = utf8; list[n++] = string;
                if (rich) { list[n++] = html; list[n++] = png; if (uri[0]) list[n++] = uris; }
                xcb_change_property(c, XCB_PROP_MODE_REPLACE, q->requestor, q->property, XCB_ATOM_ATOM, 32, (uint32_t)n, list);
            } else if (q->target == utf8 || q->target == string) {
                xcb_change_property(c, XCB_PROP_MODE_REPLACE, q->requestor, q->property, q->target, 8, (uint32_t)strlen(text), text);
            } else if (rich && q->target == html) {
                xcb_change_property(c, XCB_PROP_MODE_REPLACE, q->requestor, q->property, q->target, 8, (uint32_t)strlen(html_data), html_data);
            } else if (rich && q->target == png) {
                xcb_change_property(c, XCB_PROP_MODE_REPLACE, q->requestor, q->property, q->target, 8, 16, img_data);
            } else if (rich && q->target == uris && uri[0]) {
                xcb_change_property(c, XCB_PROP_MODE_REPLACE, q->requestor, q->property, q->target, 8, (uint32_t)strlen(uri), uri);
            } else ok = 0;
            xcb_selection_notify_event_t n = {0};
            n.response_type = XCB_SELECTION_NOTIFY; n.time = q->time; n.requestor = q->requestor; n.selection = q->selection;
            n.target = q->target; n.property = ok ? q->property : XCB_ATOM_NONE;
            xcb_send_event(c, 0, q->requestor, XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_NO_EVENT, (const char *)&n);
            xcb_flush(c);
        } else if ((ev->response_type & 0x7f) == XCB_SELECTION_CLEAR) {
            /* another client took it */
        }
        free(ev);
    }
    return 0;
}
