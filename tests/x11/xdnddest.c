/* Test helper: a fake XDND destination window for the native X11 shell's app -> desktop drag.
 * xdnddest DISPLAY X Y W H KIND  (KIND: uri, text, utf8, html, image)
 * Creates an override-redirect window with XdndAware=5, answers Enter/Position with Status,
 * requests KIND from XdndSelection on Drop (with INCR), sends XdndFinished and prints the bytes. */
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xcb/xcb.h>

static xcb_atom_t atom(xcb_connection_t *c, const char *n)
{
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, (uint16_t)strlen(n), n), NULL);
    xcb_atom_t a = r ? r->atom : 0;
    free(r);
    return a;
}

int main(int argc, char **argv)
{
    if (argc < 7) return 2;
    const char *disp = argv[1];
    int x = atoi(argv[2]), y = atoi(argv[3]), w = atoi(argv[4]), h = atoi(argv[5]);
    const char *kind = argv[6];
    const char *name = !strcmp(kind, "uri") ? "text/uri-list" : !strcmp(kind, "html") ? "text/html" :
                       !strcmp(kind, "image") ? "image/png" : !strcmp(kind, "utf8") ? "UTF8_STRING" : "text/plain;charset=utf-8";
    xcb_connection_t *c = xcb_connect(disp, NULL);
    if (xcb_connection_has_error(c)) return 1;
    xcb_screen_t *s = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    xcb_atom_t aware = atom(c, "XdndAware"), enter = atom(c, "XdndEnter"), pos = atom(c, "XdndPosition"), status = atom(c, "XdndStatus");
    xcb_atom_t drop = atom(c, "XdndDrop"), finished = atom(c, "XdndFinished"), leave = atom(c, "XdndLeave"), sel = atom(c, "XdndSelection");
    xcb_atom_t copy = atom(c, "XdndActionCopy"), typelist = atom(c, "XdndTypeList"), incr = atom(c, "INCR");
    xcb_atom_t wanted = atom(c, name), prop = atom(c, "APKLAYER_XDND_TEST");
    xcb_window_t win = xcb_generate_id(c);
    uint32_t vals[3] = { s->white_pixel, 1, XCB_EVENT_MASK_PROPERTY_CHANGE };
    xcb_create_window(c, s->root_depth, win, s->root, x, y, w, h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, s->root_visual,
                      XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, vals);
    uint32_t version = 5;
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, aware, XCB_ATOM_ATOM, 32, 1, &version);
    xcb_map_window(c, win);
    xcb_flush(c);
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("READY %u\n", (unsigned)win);

    int offered = 0, accepted = 0, waiting = 0, incr_on = 0;
    xcb_window_t source = 0;
    uint8_t *buf = NULL;
    size_t len = 0;
    time_t end = time(NULL) + 15;
    while (time(NULL) < end) {
        xcb_generic_event_t *ev;
        while ((ev = xcb_poll_for_event(c))) {
            uint8_t t = ev->response_type & 0x7f;
            if (t == XCB_CLIENT_MESSAGE) {
                xcb_client_message_event_t *e = (void *)ev;
                if (e->type == enter) {
                    source = e->data.data32[0];
                    xcb_atom_t types[64];
                    int n = 0;
                    int more = e->data.data32[1] & 1;
                    if (more) {
                        xcb_get_property_reply_t *r = xcb_get_property_reply(c, xcb_get_property(c, 0, source, typelist, XCB_ATOM_ATOM, 0, 32), NULL);
                        if (r) {
                            int nr = xcb_get_property_value_length(r) / 4;
                            const xcb_atom_t *ta = xcb_get_property_value(r);
                            if (r->type == XCB_ATOM_ATOM) for (int i = 0; i < nr && n < 64; i++) types[n++] = ta[i];
                            free(r);
                        }
                    } else {
                        for (int i = 2; i < 5; i++) if (e->data.data32[i]) types[n++] = e->data.data32[i];
                    }
                    offered = 0;
                    for (int i = 0; i < n; i++) if (types[i] == wanted) offered = 1;
                    printf("ENTER version=%u more=%d n=%d want=%d\n", (e->data.data32[1] >> 24) & 0xff, more, n, offered);
                } else if (e->type == pos) {
                    uint32_t rx = (e->data.data32[2] >> 16) & 0xffff, ry = e->data.data32[2] & 0xffff;
                    accepted = offered;
                    xcb_client_message_event_t st = { 0 };
                    st.response_type = XCB_CLIENT_MESSAGE; st.format = 32; st.window = source; st.type = status;
                    st.data.data32[0] = win;
                    st.data.data32[1] = accepted ? 3 : 0;
                    st.data.data32[4] = accepted ? copy : XCB_ATOM_NONE;
                    xcb_send_event(c, 0, source, XCB_EVENT_MASK_NO_EVENT, (const char *)&st);
                    xcb_flush(c);
                    printf("POS %u %u accept=%d\n", rx, ry, accepted);
                } else if (e->type == drop) {
                    if (!accepted) {
                        xcb_client_message_event_t fin = { 0 };
                        fin.response_type = XCB_CLIENT_MESSAGE; fin.format = 32; fin.window = source; fin.type = finished;
                        fin.data.data32[0] = win;
                        xcb_send_event(c, 0, source, XCB_EVENT_MASK_NO_EVENT, (const char *)&fin);
                        xcb_flush(c);
                        printf("REFUSED\n");
                        free(ev);
                        xcb_disconnect(c);
                        return 3;
                    }
                    waiting = 1; incr_on = 0; len = 0; free(buf); buf = NULL;
                    xcb_convert_selection(c, win, sel, wanted, prop, XCB_CURRENT_TIME);
                    xcb_flush(c);
                    printf("DROP\n");
                } else if (e->type == leave) {
                    printf("LEAVE\n");
                }
            } else if (t == XCB_SELECTION_NOTIFY && waiting) {
                xcb_selection_notify_event_t *e = (void *)ev;
                if (e->property == XCB_ATOM_NONE) {
                    printf("NO_DATA\n");
                    free(ev); free(buf); xcb_disconnect(c);
                    return 5;
                } else {
                    xcb_get_property_reply_t *r = xcb_get_property_reply(c, xcb_get_property(c, 1, win, prop, XCB_ATOM_ANY, 0, 0x1fffffff / 4), NULL);
                    if (r) {
                        if (r->type == incr) { incr_on = 1; }
                        else {
                            int n = xcb_get_property_value_length(r);
                            if (n > 0) { memcpy(buf = realloc(buf, (size_t)n), xcb_get_property_value(r), (size_t)n); len = (size_t)n; }
                            waiting = 0;
                        }
                        free(r);
                    }
                }
                if (!waiting && !incr_on) {
                    printf("DATA len=%zu hex=", len);
                    for (size_t i = 0; i < len; i++) printf("%02x", buf[i]);
                    printf("\n");
                    xcb_client_message_event_t fin = { 0 };
                    fin.response_type = XCB_CLIENT_MESSAGE; fin.format = 32; fin.window = source; fin.type = finished;
                    fin.data.data32[0] = win; fin.data.data32[1] = 1; fin.data.data32[2] = copy;
                    xcb_send_event(c, 0, source, XCB_EVENT_MASK_NO_EVENT, (const char *)&fin);
                    xcb_flush(c);
                    printf("FINISHED\n");
                    usleep(100000);   /* let the server deliver the event before this client goes away */
                    free(ev);
                    free(buf); xcb_disconnect(c);
                    return 0;
                }
            } else if (t == XCB_PROPERTY_NOTIFY && incr_on) {
                xcb_property_notify_event_t *e = (void *)ev;
                if (e->window == win && e->atom == prop && e->state == XCB_PROPERTY_NEW_VALUE) {
                    xcb_get_property_reply_t *r = xcb_get_property_reply(c, xcb_get_property(c, 1, win, prop, XCB_ATOM_ANY, 0, 0x1fffffff / 4), NULL);
                    if (r) {
                        int n = xcb_get_property_value_length(r);
                        if (n == 0) {
                            incr_on = 0; waiting = 0;
                            printf("DATA len=%zu hex=", len);
                            for (size_t i = 0; i < len; i++) printf("%02x", buf[i]);
                            printf("\n");
                            xcb_client_message_event_t fin = { 0 };
                            fin.response_type = XCB_CLIENT_MESSAGE; fin.format = 32; fin.window = source; fin.type = finished;
                            fin.data.data32[0] = win; fin.data.data32[1] = 1; fin.data.data32[2] = copy;
                            xcb_send_event(c, 0, source, XCB_EVENT_MASK_NO_EVENT, (const char *)&fin);
                            xcb_flush(c);
                            usleep(100000);
                            free(r); free(ev); free(buf); xcb_disconnect(c);
                            return 0;
                        }
                        uint8_t *b = realloc(buf, len + (size_t)n);
                        if (b) {
                            buf = b;
                            memcpy(buf + len, xcb_get_property_value(r), (size_t)n);
                            len += (size_t)n;
                        }
                        free(r);
                    }
                }
            }
            free(ev);
        }
        struct pollfd pfd = { xcb_get_file_descriptor(c), POLLIN, 0 };
        poll(&pfd, 1, 50);
    }
    printf("TIMEOUT\n");
    free(buf);
    xcb_disconnect(c);
    return 4;
}
