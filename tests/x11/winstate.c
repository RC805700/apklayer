/* Test helper: sets the ICCCM WM_STATE property of a window (1 NormalState, 3 IconicState) as a window manager does. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xcb/xcb.h>

int main(int argc, char **argv)
{
    if (argc < 4) return 2;
    xcb_connection_t *c = xcb_connect(argv[1], NULL);
    if (xcb_connection_has_error(c)) { fprintf(stderr, "connect failed: %s\n", argv[1]); return 1; }
    xcb_intern_atom_reply_t *a = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, 8, "WM_STATE"), NULL);
    if (!a) return 1;
    uint32_t state = (uint32_t)atoi(argv[3]);
    xcb_window_t win = (xcb_window_t)strtoul(argv[2], NULL, 0);
    xcb_void_cookie_t ck = xcb_change_property_checked(c, XCB_PROP_MODE_REPLACE, win, a->atom, a->atom, 32, 1, &state);
    xcb_generic_error_t *e = xcb_request_check(c, ck);
    if (e) { fprintf(stderr, "set WM_STATE: X error %d\n", e->error_code); return 1; }
    xcb_flush(c);
    xcb_disconnect(c);
    return 0;
}
