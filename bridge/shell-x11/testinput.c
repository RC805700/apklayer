/* Test input (tests/lib/instance.py inject), as bridge/shell/testinput.c: a test drives one window without
 * the shared desktop. Here it enters the X11 backend's own paths (the key translation, the touch and pointer
 * senders, the CONFIGURE logic). Only with APKLAYER_TEST_INPUT=1: otherwise any app could type into another. */
#include "x11shell.h"
#include <math.h>

static struct window *find(const char *name)
{
    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *w = &windows[i];
        if (w->client && w->configured && (!strcmp(W_TARGET(w)->pkg, name) || !strcmp(w->title, name))) return w;
    }
    return NULL;
}

/* TEST_WHEEL: a wheel over w: a=dx, b=dy (+ = right/down, notches), c flags: 1 in 1/120 notches (a hi-res
 * wheel), 2 a finger's continuous scroll (15 units a notch), 4 Shift held. */
static int32_t inject_wheel(struct window *w, int dx, int dy, int flags)
{
    double nx = flags & 1 ? dx / 120.0 : flags & 2 ? dx / 15.0 : dx;
    double ny = flags & 1 ? dy / 120.0 : flags & 2 ? dy / 15.0 : dy;
    int lx = w->cfg_w / 2, ly = w->cfg_h / 2;
    window_to_app(w, &lx, &ly);
    int32_t v[6] = { W_ID(w), window_px(w, lx), window_px(w, ly), (int32_t)lround(-ny * 10000), (int32_t)lround(nx * 10000),
                     flags & 4 ? 1 : 0 };
    send_msg(W_TARGET(w), MSG_SCROLL, v, 6);
    return 0;
}

/* TEST_PEN: "x y pressure tilt_x tilt_y rotation distance buttons tool slider wheel" in content pixels/degrees
 * (0..1 pressure/distance/slider scale; buttons bit0 stylus, bit1 stylus2; tool 0 pen, 1 eraser), "out" leaves. */
static struct { struct window *w; int in, down, buttons; int type; } pen;
static int32_t inject_pen(struct window *w, const char *text)
{
    if (!strcmp(text, "out")) {
        if (!pen.w) return 0;
        int x = 0, y = 0;
        send_msg(W_TARGET(pen.w), MSG_TABLET, (int32_t[]){ W_ID(pen.w), 10 /* A_HOVER_EXIT */, x, y, pen.type, pen.buttons, 0, 0, 0, 0, 0, 0, 0 }, 13);
        memset(&pen, 0, sizeof pen);
        return 0;
    }
    double x, y, pressure, tx = 0, ty = 0, rot = 0, dist = 0, buttons = 0, eraser = 0, slider = 0, wheel = 0;
    if (sscanf(text, "%lf %lf %lf %lf %lf %lf %lf %lf %lf %lf %lf", &x, &y, &pressure, &tx, &ty, &rot, &dist, &buttons, &eraser, &slider, &wheel) < 3) return -3;
    if (pen.w && pen.w != w) return -2;
    if (!pen.in) {
        pen.w = w; pen.in = 1; pen.type = eraser ? 4 : 2;
        int lx = (int)x, ly = (int)y; window_to_app(w, &lx, &ly);
        send_msg(W_TARGET(w), MSG_TABLET, (int32_t[]){ W_ID(w), 9 /* A_HOVER_ENTER */, window_px(w, lx), window_px(w, ly), pen.type, 0, 0, 0, 0, 0, 0, 0, 0 }, 13);
    }
    int action;
    if (pressure > 0 && !pen.down) { pen.down = 1; action = 0; }
    else if (pressure <= 0 && pen.down) { pen.down = 0; action = 1; }
    else action = pen.down ? 2 : 7;
    int btns = ((int)buttons & 1 ? 32 : 0) | ((int)buttons & 2 ? 64 : 0);
    if (btns != pen.buttons) pen.buttons = btns;
    int lx = (int)x, ly = (int)y;
    window_to_app(w, &lx, &ly);
    int32_t v[13] = { W_ID(w), action, window_px(w, lx), window_px(w, ly), pen.type, pen.buttons,
                      (int32_t)lround(pressure * 10000), (int32_t)lround(dist * 10000), (int32_t)lround(tx * 100), (int32_t)lround(ty * 100),
                      (int32_t)lround(rot * 100), (int32_t)lround(slider * 10000), (int32_t)lround(wheel) };
    send_msg(W_TARGET(w), MSG_TABLET, v, 13);
    return 0;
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
    case TEST_WHEEL: return inject_wheel(w, v[1], v[2], v[3]);
    case TEST_PEN: return inject_pen(w, text);
    case TEST_SCALE: if (v[1] < 100 || v[1] > 400) return -3; w->pref_scale = v[1]; window_send_configure(w); return 0;
    case TEST_OUTPUT: return window_test_output(w, v[1]);
    case TEST_SUSPEND: w->minimized = v[1] ? 1 : 0; window_send_state(w); return 0;
    case TEST_LAYOUT: return kb_inject_layout(text);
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
