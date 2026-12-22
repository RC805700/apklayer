/* Test input (tests/lib/instance.py inject), as bridge/shell/testinput.c: a test drives one window without
 * the shared desktop. Here it enters the X11 backend's own paths (the key translation, the touch and pointer
 * senders, the CONFIGURE logic). Only with APKLAYER_TEST_INPUT=1: otherwise any app could type into another. */
#include "x11shell.h"

static struct window *find(const char *name)
{
    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *w = &windows[i];
        if (w->client && w->configured && (!strcmp(W_TARGET(w)->pkg, name) || !strcmp(w->title, name))) return w;
    }
    return NULL;
}

/* v: {kind, a, b, c}; text: the step's text. Result: 0 done, -2 not possible now, -3 refused/malformed. */
static int32_t inject(struct window *w, const int32_t *v, const char *text)
{
    switch (v[0]) {
    case TEST_FOCUS:
        if (v[1]) { keyboard_focus = NULL; window_focus(w, 0); return 0; }
        keyboard_focus = pointer_focus = w;
        window_focus(w, 1);
        return 0;
    case TEST_KEY: {
        /* the real key path (input.c x11_key): the key mapping, ibus, then the app.
         * c carries modifiers to hold for it (Android meta bits: 0x1000 Ctrl), as the seat's state does. */
        int saved = inject_meta;
        inject_meta = v[3];
        kb_inject_key(w, (uint32_t)v[1], v[2]);
        inject_meta = saved;
        return 0;
    }
    case TEST_POINTER: {
        /* as input.c button_event: a press in the navigation strip is the bar's */
        if (v[3] != 0 && window_nav_strip(w, v[2])) { nav_press(w, v[1], v[3] > 0); return 0; }
        int kind = v[3] == 0 ? (v[2] ? EV_MOVE : EV_HOVER) : v[3] > 0 ? EV_DOWN : EV_UP;
        send_input(w, kind, v[1], v[2]);
        return 0;
    }
    case TEST_TOUCH:
        send_msg(W_TARGET(w), MSG_TOUCH, (int32_t[]){ W_ID(w), v[1], 0, v[2], v[3] }, 5);
        return 0;
    case TEST_TEXT: return ime_inject(w, text, v[1]);
    case TEST_IME: if (v[1] < 0) return -3; w->ime_px = v[1]; window_send_configure(w); return 0;
    case TEST_RESIZE: w->client_w = v[1] > 0 ? v[1] : w->client_w; w->client_h = v[2] > 0 ? v[2] : w->client_h; window_send_configure(w); return 0;
    case TEST_MAXIMIZE:
        ewmh_state(w->xwin, v[1] ? atom_net_wm_state_max_v : atom_net_wm_state_max_v, v[1]);
        ewmh_state(w->xwin, atom_net_wm_state_max_h, v[1]);
        xcb_flush(xc);
        return 0;
    case TEST_CLOSE: window_close(w); return 0;
    case TEST_OVERLAY: return keymap_dump(w, text);   /* the editor's overlay as a PNG (-2: not editing) */
    default: return -3;
    }
}

/* TEST_INPUT {i32 kind, a, b, c} utf8 window "\0" utf8 text; answered with TEST_DONE {i32 result}. */
void test_input(struct client *c, const uint8_t *p, uint32_t len)
{
    static int allowed = -1;
    if (allowed < 0) {
        const char *e = getenv("APKLAYER_TEST_INPUT");
        allowed = e && !strcmp(e, "1");
    }
    int32_t result = -3;
    if (allowed && len > 16 && len - 16 < 4096) {
        int32_t v[4];
        char text[4096];
        size_t n = len - 16;
        memcpy(v, p, 16);
        memcpy(text, p + 16, n);
        text[n] = 0;
        size_t name_len = strlen(text);
        struct window *w = find(text);
        result = w ? inject(w, v, name_len < n ? text + name_len + 1 : "") : -1;
        if (debug_input) fprintf(stderr, "[x11-shell] test input %d (%d,%d,%d) to \"%s\": %d\n", v[0], v[1], v[2], v[3], text, result);
    }
    send_msg(c, MSG_TEST_DONE, &result, 1);
}
