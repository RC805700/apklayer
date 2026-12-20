/* Test input (tests/lib/instance.py inject), as bridge/shell/testinput.c: a test drives one window without
 * the shared desktop. Here it enters the X11 backend's own paths (the key translation, the touch and pointer
 * senders, the CONFIGURE logic). Only with APKLAYER_TEST_INPUT=1: otherwise any app could type into another. */
#include "x11shell.h"
#include <xkbcommon/xkbcommon.h>

static struct xkb_keymap *km;
static struct xkb_state *st;

static struct window *find(const char *name)
{
    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *w = &windows[i];
        if (w->client && w->configured && (!strcmp(W_TARGET(w)->pkg, name) || !strcmp(w->title, name))) return w;
    }
    return NULL;
}

/* evdev code -> Android keycode and unicode, through a US keymap (keyboard.c's physical_code): the position, as
 * a game or a shortcut reads it. */
static int32_t key_code(uint32_t evdev, int32_t *uni)
{
    if (!km) {
        struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        km = ctx ? xkb_keymap_new_from_names(ctx, &(struct xkb_rule_names){ .layout = "us" }, XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
        st = km ? xkb_state_new(km) : NULL;
        if (ctx) xkb_context_unref(ctx);
    }
    *uni = 0;
    if (!km || !st) return 0;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(st, evdev + 8);
    uint32_t ch = xkb_keysym_to_utf32(sym);
    *uni = (int32_t)ch;
    if (ch >= 'a' && ch <= 'z') return 29 + (int32_t)(ch - 'a');
    if (ch >= '0' && ch <= '9') return 7 + (int32_t)(ch - '0');
    switch (sym) {
    case XKB_KEY_Return: return 66;
    case XKB_KEY_BackSpace: return 67;
    case XKB_KEY_Tab: return 61;
    case XKB_KEY_space: return 62;
    case XKB_KEY_Escape: return 4;
    case XKB_KEY_Delete: return 112;
    case XKB_KEY_Home: return 3;
    case XKB_KEY_End: return 123;
    case XKB_KEY_Up: return 19;
    case XKB_KEY_Down: return 20;
    case XKB_KEY_Left: return 21;
    case XKB_KEY_Right: return 22;
    default: return 0;
    }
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
        /* as the real key path (input.c key_event): a mapped key becomes a finger and goes no further.
         * c carries modifiers to hold for it (Android meta bits: 0x1000 Ctrl), as the seat's state does. */
        int saved = inject_meta;
        inject_meta = v[3];
        int eaten = keymap_key(w, v[1], v[2]);
        inject_meta = saved;
        if (eaten) return 0;
        int32_t uni;
        int32_t code = key_code((uint32_t)v[1], &uni);
        send_msg(W_TARGET(w), MSG_KEY, (int32_t[]){ W_ID(w), v[2] ? 0 : 1, code, uni, 0 }, 5);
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
