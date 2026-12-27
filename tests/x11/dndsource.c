#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <xcb/xcb.h>
static xcb_atom_t intern(xcb_connection_t *c, const char *n) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, (uint16_t)strlen(n), n), NULL);
    xcb_atom_t a = r ? r->atom : 0; free(r); return a;
}
int main(int argc, char **argv) {
    if (argc < 4) return 2;
    const char *disp = argv[1];
    xcb_window_t target = (xcb_window_t)strtoul(argv[2], NULL, 0);
    const char *kind = argv[3], *val = argc > 4 ? argv[4] : "";
    xcb_connection_t *c = xcb_connect(disp, NULL);
    xcb_screen_t *s = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    xcb_window_t w = xcb_generate_id(c);
    xcb_create_window(c, 0, w, s->root, 0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0, NULL);
    xcb_atom_t xdnd_enter = intern(c, "XdndEnter"), xdnd_pos = intern(c, "XdndPosition"), xdnd_drop = intern(c, "XdndDrop");
    xcb_atom_t xdnd_sel = intern(c, "XdndSelection"), xdnd_copy = intern(c, "XdndActionCopy");
    xcb_atom_t xdnd_leave = intern(c, "XdndLeave");
    xcb_atom_t type, utf8 = intern(c, "UTF8_STRING"), html = intern(c, "text/html"), png = intern(c, "image/png"), uri = intern(c, "text/uri-list");
    char data[4096]; size_t len = 0;
    if (!strcmp(kind, "uri")) { type = uri; len = (size_t)snprintf(data, sizeof data, "file://%s\r\n", val); }
    else if (!strcmp(kind, "image")) { type = png; memcpy(data, "\x89PNG\r\n\x1a\nfakedrop", len = 15); }
    else if (!strcmp(kind, "html")) { type = html; len = (size_t)snprintf(data, sizeof data, "<i>%s</i>", val); }
    else { type = utf8; len = (size_t)snprintf(data, sizeof data, "%s", val); }
    xcb_set_selection_owner(c, w, xdnd_sel, XCB_CURRENT_TIME);
    xcb_flush(c);
    xcb_client_message_event_t ev = {0};
    ev.response_type = XCB_CLIENT_MESSAGE; ev.format = 32;
    ev.window = target; ev.type = xdnd_enter;
    ev.data.data32[0] = w; ev.data.data32[1] = 5u << 24; ev.data.data32[2] = type;
    xcb_send_event(c, 0, target, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
    memset(&ev, 0, sizeof ev);
    ev.response_type = XCB_CLIENT_MESSAGE; ev.format = 32;
    ev.window = target; ev.type = xdnd_pos;
    int rx = s->width_in_pixels / 2 + 10, ry = s->height_in_pixels / 2 + 20;
    ev.data.data32[0] = w; ev.data.data32[2] = ((uint32_t)rx << 16) | (uint32_t)ry; ev.data.data32[3] = XCB_CURRENT_TIME; ev.data.data32[4] = xdnd_copy;
    xcb_send_event(c, 0, target, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
    if (!strcmp(kind, "hover")) {  /* stay over the target: Enter, Position, a moved Position, Leave; no drop */
        xcb_flush(c);
        usleep(250000);
        ev.data.data32[2] = ((uint32_t)(rx + 15) << 16) | (uint32_t)(ry + 10);
        xcb_send_event(c, 0, target, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
        xcb_flush(c);
        usleep(250000);
        memset(&ev, 0, sizeof ev);
        ev.response_type = XCB_CLIENT_MESSAGE; ev.format = 32;
        ev.window = target; ev.type = xdnd_leave; ev.data.data32[0] = w;
        xcb_send_event(c, 0, target, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
        xcb_flush(c);
        usleep(150000);
        xcb_disconnect(c);
        return 0;
    }
    memset(&ev, 0, sizeof ev);
    ev.response_type = XCB_CLIENT_MESSAGE; ev.format = 32;
    ev.window = target; ev.type = xdnd_drop;
    ev.data.data32[0] = w; ev.data.data32[2] = XCB_CURRENT_TIME;
    xcb_send_event(c, 0, target, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
    xcb_flush(c);
    int served = 0;
    time_t end = time(NULL) + 3;
    while (time(NULL) < end && served < 1) {
        xcb_generic_event_t *e = xcb_poll_for_event(c);
        if (!e) { usleep(20000); continue; }
        if ((e->response_type & 0x7f) == XCB_SELECTION_REQUEST) {
            xcb_selection_request_event_t *q = (void *)e;
            if (q->target == type) {
                xcb_change_property(c, XCB_PROP_MODE_REPLACE, q->requestor, q->property, q->target, 8, (uint32_t)len, data);
            } else {
                xcb_atom_t tlist[4] = { intern(c, "TARGETS"), type, utf8, html }; (void)tlist;
            }
            xcb_selection_notify_event_t n = {0};
            n.response_type = XCB_SELECTION_NOTIFY; n.time = q->time; n.requestor = q->requestor; n.selection = q->selection;
            n.target = q->target; n.property = q->target == type ? q->property : XCB_ATOM_NONE;
            xcb_send_event(c, 0, q->requestor, XCB_EVENT_MASK_NO_EVENT, (const char *)&n);
            xcb_flush(c);
            served++;
        }
        free(e);
    }
    usleep(100000);
    xcb_disconnect(c);
    return served ? 0 : 1;
}
