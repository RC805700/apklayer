/* Core X11 keyboard and pointer input -> the app's MSG_KEY / MSG_INPUT / MSG_SCROLL.
 * XI2 tablet/touch, pointer capture and IME are not wired up yet (see docs/PLAN.md). */
#include "x11shell.h"
#include <xcb/xcb_keysyms.h>
#include <xkbcommon/xkbcommon.h>

static xcb_key_symbols_t *symbols;

long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* From bridge/shell/keyboard.c: keysym -> Android keycode, unicode from the keysym. */
int32_t x11_keysym_to_android(uint32_t sym, int32_t *uni)
{
    uint32_t ch = xkb_keysym_to_utf32(sym);
    *uni = (int32_t)ch;
    if (ch >= 'a' && ch <= 'z') return 29 + (int32_t)(ch - 'a');
    if (ch >= 'A' && ch <= 'Z') return 29 + (int32_t)(ch - 'A');
    if (ch >= '0' && ch <= '9') return 7 + (int32_t)(ch - '0');
    if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F12) return 131 + (int32_t)(sym - XKB_KEY_F1);
    switch (sym) {
    case XKB_KEY_Insert: return 124;
    case XKB_KEY_Caps_Lock: return 115;
    case XKB_KEY_Num_Lock: return 143;
    case XKB_KEY_Scroll_Lock: return 116;
    case XKB_KEY_Menu: return 82;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: return 66;
    case XKB_KEY_BackSpace: return 67;
    case XKB_KEY_Tab: return 61;
    case XKB_KEY_space: return 62;
    case XKB_KEY_Escape: case XKB_KEY_XF86Back: return 4;
    case XKB_KEY_Delete: return 112;
    case XKB_KEY_Home: return 3;
    case XKB_KEY_End: return 123;
    case XKB_KEY_Page_Up: return 92;
    case XKB_KEY_Page_Down: return 93;
    case XKB_KEY_Up: return 19;
    case XKB_KEY_Down: return 20;
    case XKB_KEY_Left: return 21;
    case XKB_KEY_Right: return 22;
    case XKB_KEY_Shift_L: return 59;
    case XKB_KEY_Shift_R: return 60;
    case XKB_KEY_Control_L: return 129;
    case XKB_KEY_Control_R: return 130;
    case XKB_KEY_Alt_L: return 57;
    case XKB_KEY_Alt_R: return 58;
    case XKB_KEY_Meta_L: case XKB_KEY_Super_L: return 117;
    case XKB_KEY_Meta_R: case XKB_KEY_Super_R: return 118;
    default: return 0;
    }
}

static uint32_t meta(uint16_t state)
{
    uint32_t m = 0;
    if (state & 1) m |= 1;             /* Shift */
    if (state & 8) m |= 2;             /* Mod1 = Alt */
    if (state & 4) m |= 0x1000;        /* Control */
    if (state & 64) m |= 0x10000;      /* Mod4 = Super/Meta */
    return m;
}

static uint16_t last_state;           /* the modifiers of the last input event: the key mapping asks (kb_android_meta) */
int inject_meta;                      /* test input (testinput.c): modifiers to hold for one mapped key */
uint32_t kb_android_meta(void) { return meta(last_state) | (uint32_t)inject_meta; }

/* A key press or release by evdev code (X keycodes are evdev + 8): the key mapping, then
 * the desktop's input method (ibus: a consumed key's text comes back as IME signals, and
 * the release of a consumed key is swallowed with it), then the app. Test input enters
 * here too (testinput.c TEST_KEY). */
void x11_key(struct window *w, uint32_t evdev, uint16_t state, int down)
{
    last_state = state;
    if (keymap_key(w, (int)evdev, down)) return;  /* a mapped key is a finger, not a key (keymap.c) */
    xcb_keycode_t kc = (xcb_keycode_t)(evdev + 8);
    xcb_keysym_t sym = xcb_key_symbols_get_keysym(symbols, kc, 0);
    static int ime_eaten;
    if (!down && ime_eaten == (int)kc) { ime_eaten = 0; return; }
    if (down && (ibus_key(w, kc, state, sym) || fcitx_key(w, kc, state, sym))) { ime_eaten = (int)kc; return; }
    int32_t uni = 0;
    int32_t code = x11_keysym_to_android(sym, &uni);
    int32_t v[5] = { W_ID(w), down ? 0 : 1, code, uni, (int32_t)meta(state) };
    send_msg(W_TARGET(w), MSG_KEY, v, 5);
    if (debug_input) fprintf(stderr, "[x11-shell] key %u -> %d '%c' %s\n", kc, code, uni ? (char)uni : '?', down ? "down" : "up");
    last_input_serial++;
}

static void key_event(struct window *w, xcb_key_press_event_t *e, int down)
{
    x11_key(w, (uint32_t)e->detail - 8, e->state, down);
}

/* EWMH _NET_WM_MOVERESIZE: the window manager moves or resizes the window (edges, Alt+drag). */
static void moveresize(struct window *w, int x_root, int y_root, int direction, uint32_t button)
{
    xcb_client_message_event_t ev = { 0 };
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = w->xwin;
    ev.type = atom_net_moveresize;
    ev.data.data32[0] = (uint32_t)x_root;
    ev.data.data32[1] = (uint32_t)y_root;
    ev.data.data32[2] = (uint32_t)direction;   /* 8 move; 0 top-left .. 7 bottom-right resize */
    ev.data.data32[3] = button;
    ev.data.data32[4] = 1;                     /* source: application */
    xcb_send_event(xc, 0, root_window, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY, (const char *)&ev);
    xcb_flush(xc);
}

static int resize_direction(const struct window *w, int x, int y)
{
    if (!w || w->mobile || w->fullscreen) return -1;
    const int edge = 8;
    int left = x < edge, right = x > w->client_w - edge, top = y < edge, bottom = y > w->client_h - edge;
    if (top && left) return 0;
    if (top) return top && right ? 2 : 1;
    if (bottom) return left ? 6 : right ? 4 : 5;
    if (left) return 3;
    if (right) return 7;
    return -1;
}

/* X button numbers as evdev codes (the codes the key mapping binds: BTN_LEFT ... BTN_EXTRA). */
static uint32_t evdev_button(uint32_t b)
{
    switch (b) {
    case 1: return 0x110;  /* BTN_LEFT */
    case 2: return 0x112;  /* BTN_MIDDLE */
    case 3: return 0x111;  /* BTN_RIGHT */
    case 8: return 0x113;  /* BTN_SIDE */
    case 9: return 0x114;  /* BTN_EXTRA */
    default: return b;
    }
}

static void button_event(struct window *w, xcb_button_press_event_t *e, int down)
{
    int x = e->event_x, y = e->event_y;
    uint32_t b = e->detail;
    last_state = e->state;
    int32_t v[6];
    if (b == 4 || b == 5 || b == 6 || b == 7) {
        if (!down || window_nav_strip(w, y)) return;
        int vertical = b <= 5;
        int dir = (b == 4 || b == 6) ? 1 : -1;
        v[0] = W_ID(w); v[1] = x; v[2] = y;
        v[3] = vertical ? dir * 10000 : 0;
        v[4] = vertical ? 0 : dir * 10000;
        v[5] = (int32_t)meta(e->state);
        send_msg(W_TARGET(w), MSG_SCROLL, v, 6);
        return;
    }
    if (keymap_button(w, evdev_button(b), down, x, y)) return;  /* a mapped button is a finger (keymap.c) */
    if (b == 8 || b == 9) {  /* the mouse's back/side button is Android's Back */
        if (down) window_send_back(w, 0);
        return;
    }
    if (b == 1 && (window_nav_strip(w, y) || (down && w->nav.pressed >= 0))) {
        nav_press(w, x, down);   /* the display-composed bar: ripple on press, Back on release (nav.c) */
        return;
    }
    if (b == 1 && down) {
        int dir = resize_direction(w, x, y);
        if (dir >= 0) { moveresize(w, e->root_x, e->root_y, dir, b); return; }
        if (meta(e->state) & 2) { moveresize(w, e->root_x, e->root_y, 8, b); return; }   /* Alt+drag moves */
    }
    if (b == 3) send_input(w, EV_SECONDARY, x, y);
    else send_input(w, down ? EV_DOWN : EV_UP, x, y);
    if (down) { pointer_focus = w; keyboard_focus = w; last_input_serial++; }
}

void input_init(void)
{
    symbols = xcb_key_symbols_alloc(xc);
}

void input_events(xcb_generic_event_t *ev)
{
    uint8_t type = ev->response_type & 0x7f;
    if (type == XCB_KEY_PRESS || type == XCB_KEY_RELEASE) {
        xcb_key_press_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->event);
        if (w) key_event(w, e, type == XCB_KEY_PRESS);
    } else if (type == XCB_BUTTON_PRESS || type == XCB_BUTTON_RELEASE) {
        xcb_button_press_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->event);
        if (w) button_event(w, e, type == XCB_BUTTON_PRESS);
    } else if (type == XCB_MOTION_NOTIFY) {
        xcb_motion_notify_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->event);
        if (w) {
            if (keymap_pointer(w, e->event_x, e->event_y)) return;  /* an editor drag of a mark (keymap.c) */
            cursor_for(w, e->event_x, e->event_y);
            send_input(w, (e->state & (1u << 8)) ? EV_MOVE : EV_HOVER, e->event_x, e->event_y);
        }
    } else if (type == XCB_ENTER_NOTIFY) {
        xcb_enter_notify_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->event);
        if (w) { pointer_focus = w; cursor_for(w, e->event_x, e->event_y); send_input(w, EV_HOVER, e->event_x, e->event_y); }
    } else if (type == XCB_LEAVE_NOTIFY) {
        xcb_leave_notify_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->event);
        if (w && pointer_focus == w) pointer_focus = NULL;
    } else if (type == XCB_FOCUS_IN || type == XCB_FOCUS_OUT) {
        xcb_focus_in_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->event);
        if (type == XCB_FOCUS_IN) { if (w) keymap_enter(w); }
        else if (keyboard_focus == w || !w) keymap_leave();  /* fingers lift */
    }
}

void keyboard_inject_focus(struct window *w) { (void)w; }
