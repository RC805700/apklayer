/* Core X11 pointer input -> the app's MSG_INPUT / MSG_SCROLL; keys go through
 * keyboard.c (xkbcommon). XI2 touch/pen and pointer capture are in xi2.c. */
#include "x11shell.h"

long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* The window the left button went down on: an app's global drag (MSG_DRAG_OUT) starts from it,
 * and the X server's implicit grab keeps sending the held pointer's motion and release there. */
static struct window *press_win;

struct window *pointer_drag_origin(struct client *c)
{
    return press_win && press_win->client && W_TARGET(press_win) == c ? press_win : NULL;
}

void pointer_drag_taken(void) { press_win = NULL; }

/* Pointer motion coalescing (apklayer patch, as bridge/shell/pointer.c): a 1000 Hz mouse
 * generates far more MSG_INPUTs than the display's refresh. The first motion after a pause goes
 * at once; subsequent ones within one display frame wait, and only the newest is sent. Buttons,
 * wheel, leave and keys flush first so their order after the motion is kept.
 * APKLAYER_POINTER_COALESCE=0: every motion as before. */
static struct { struct window *w; int32_t type; int x, y, pending; long long last_us; } mot;

static long long mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static long long motion_interval_us(void)
{
    int mhz = output_refresh_mhz > 0 ? output_refresh_mhz : 60000;
    long long us = 1000000000LL / mhz;
    return us < 4000 ? 4000 : us;
}

void pointer_motion_flush(void)
{
    if (!mot.pending) return;
    mot.pending = 0;
    mot.last_us = mono_us();
    send_input(mot.w, mot.type, mot.x, mot.y);
}

static void motion_queue(struct window *w, int32_t type, int x, int y)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("APKLAYER_POINTER_COALESCE"); on = !(e && !strcmp(e, "0")); }
    if (mot.pending && (mot.w != w || mot.type != type)) pointer_motion_flush();
    mot.w = w; mot.type = type; mot.x = x; mot.y = y; mot.pending = 1;
    if (!on || mono_us() - mot.last_us >= motion_interval_us()) pointer_motion_flush();
}

int pointer_motion_timeout(void)
{
    if (!mot.pending) return -1;
    long long left = mot.last_us + motion_interval_us() - mono_us();
    return left <= 0 ? 0 : (int)((left + 999) / 1000);
}

void pointer_motion_due(void)
{
    if (mot.pending && mono_us() - mot.last_us >= motion_interval_us()) pointer_motion_flush();
}

void pointer_forget_window(struct window *w)
{
    if (press_win == w) press_win = NULL;
    if (mot.w == w) mot.pending = 0, mot.w = NULL;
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
    int x = e->event_x, y = e->event_y;   /* physical window pixels */
    int lx, ly;
    window_input_logical(w, x, y, &lx, &ly);
    uint32_t b = e->detail;
    int32_t v[7];
    if (b == 4 || b == 5 || b == 6 || b == 7) {
        if (!down || window_nav_strip(w, y)) return;
        int vertical = b <= 5;
        int dir = (b == 4 || b == 6) ? 1 : -1;
        int ax = lx, ay = ly;
        window_to_app(w, &ax, &ay);
        v[0] = W_ID(w); v[1] = window_px(w, ax); v[2] = window_px(w, ay);
        v[3] = vertical ? dir * 10000 : 0;
        v[4] = vertical ? 0 : dir * 10000;
        v[5] = (int32_t)kb_core_meta(e->state);
        send_msg(W_TARGET(w), MSG_SCROLL, v, 6);
        return;
    }
    if (keymap_button(w, evdev_button(b), down, lx, ly)) return;  /* a mapped button is a finger (keymap.c) */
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
        if (kb_core_meta(e->state) & 2) { moveresize(w, e->root_x, e->root_y, 8, b); return; }   /* Alt+drag moves */
    }
    if (b == 1) {
        if (down) press_win = w;
        else if (press_win == w) press_win = NULL;
    }
    send_input(w, b == 3 ? EV_SECONDARY : down ? EV_DOWN : EV_UP, lx, ly);
    if (down) { pointer_focus = w; keyboard_focus = w; last_input_serial++; }
}

void input_init(void)
{
    kb_init();
}

void input_events(xcb_generic_event_t *ev)
{
    uint8_t type = ev->response_type & 0x7f;
    if (type != XCB_MOTION_NOTIFY) pointer_motion_flush();  /* keep button/key/wheel order after any queued motion */
    /* An app drag is out on the desktop: the shell owns the held pointer (XDND source, dnd.c). */
    if (dnd_source_active()) {
        if (type == XCB_MOTION_NOTIFY) {
            xcb_motion_notify_event_t *e = (void *)ev;
            dnd_source_motion(e->root_x, e->root_y);
            return;
        }
        if (type == XCB_BUTTON_RELEASE) {
            xcb_button_press_event_t *e = (void *)ev;
            if (e->detail == 1) {
                pointer_drag_taken();
                dnd_source_release(e->root_x, e->root_y);
            }
            return;
        }
        if (type == XCB_BUTTON_PRESS) return;
        if (type == XCB_ENTER_NOTIFY) {
            xcb_enter_notify_event_t *e = (void *)ev;
            struct window *w = window_for_window(e->event);
            if (w) pointer_focus = w;
            return;
        }
        if (type == XCB_LEAVE_NOTIFY) {
            xcb_leave_notify_event_t *e = (void *)ev;
            struct window *w = window_for_window(e->event);
            if (w && pointer_focus == w) pointer_focus = NULL;
            return;
        }
    }
    if (type == XCB_KEY_PRESS || type == XCB_KEY_RELEASE) {
        xcb_key_press_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->event);
        if (w) kb_key_event(w, e, type == XCB_KEY_PRESS);
    } else if (type == XCB_BUTTON_PRESS || type == XCB_BUTTON_RELEASE) {
        xcb_button_press_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->event);
        if (w) button_event(w, e, type == XCB_BUTTON_PRESS);
    } else if (type == XCB_MOTION_NOTIFY) {
        xcb_motion_notify_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->event);
        if (w) {
            int lx, ly;
            window_input_logical(w, e->event_x, e->event_y, &lx, &ly);
            if (keymap_pointer(w, lx, ly)) return;  /* an editor drag of a mark (keymap.c) */
            cursor_for(w, e->event_x, e->event_y);
            motion_queue(w, (e->state & (1u << 8)) ? EV_MOVE : EV_HOVER, lx, ly);
        }
    } else if (type == XCB_ENTER_NOTIFY) {
        xcb_enter_notify_event_t *e = (void *)ev;
        struct window *w = window_for_window(e->event);
        if (w) {
            int lx, ly;
            window_input_logical(w, e->event_x, e->event_y, &lx, &ly);
            pointer_focus = w; cursor_for(w, e->event_x, e->event_y); send_input(w, EV_HOVER, lx, ly);
        }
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
